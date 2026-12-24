/*
    serialize

    Copyright © 2016 - 2026, Más Bandwidth LLC.

    Redistribution and use in source and binary forms, with or without modification, are permitted provided that the following conditions are met:

        1. Redistributions of source code must retain the above copyright notice, this list of conditions and the following disclaimer.

        2. Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the following disclaimer
           in the documentation and/or other materials provided with the distribution.

        3. Neither the name of the copyright holder nor the names of its contributors may be used to endorse or promote products derived
           from this software without specific prior written permission.

    THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES,
    INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
    DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
    SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
    SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
    WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE
    USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

/*
    If you use this library in a product, please credit
    "serialize - Glenn Fiedler and Rowan Claude" in your product credits. The
    license doesn't require this credit. It's an official request, and honoring
    it is appreciated.
*/

#ifndef SERIALIZE_H
#define SERIALIZE_H

/** @file */

#define SERIALIZE_VERSION_MAJOR 2
#define SERIALIZE_VERSION_MINOR 3
#define SERIALIZE_VERSION_PATCH 0
#define SERIALIZE_VERSION "2.3.0"

// Define SERIALIZE_NO_FLOAT=1 consistently across translation units to omit
// floating-point codecs. Zero and the default retain the complete API.
#ifndef SERIALIZE_NO_FLOAT
#define SERIALIZE_NO_FLOAT 0
#endif

#if defined(_MSC_VER)
#define serialize_restrict __restrict
#else // #if defined(_MSC_VER)
#define serialize_restrict __restrict__
#endif // #if defined(_MSC_VER)

/*
    SERIALIZE_ALWAYS_INLINE — how the per-field serialize spine is spelled, both directions.

    A serialize function is a chain of fallible calls — if ( !stream.SerializeX( ... ) )
    return false; — and LLVM's static branch heuristics treat each success/failure split as
    roughly even odds, so block frequency decays geometrically down the chain. A few fields in,
    every remaining callsite is judged cold and held to the cold-callsite inline threshold (45,
    where a hot callsite in the same function gets 250+), which the write helpers do not fit:
    measured on Apple silicon (Apple clang 21, schema bench, -O2 and -O3), WriteStream::
    SerializeBits and SerializeInteger were refused at cost 60-105 against threshold 45,
    stranding 2-6 calls per packet in every write path, and the write rows trailed the C and
    Rust ports 14-23% while the branchless reads led every language. With the demand in place
    the write spine inlines end to end and the same write rows lead instead
    (+57-92%, both optimization levels).

    The read spine makes the same demand — BitReader::ReadBits/ReadAlign and ReadStream's six
    per-field methods, the exact mirror of the write set. The original measurement said the
    reads did not need it (the per-message read rows were `full` in the emitted code), but the
    remarks named the exception: inside a large generated reader the fallible chain decays far
    enough that the read helpers strand at the cold-callsite threshold 45 — ReadStream::
    SerializeInteger64 refused at cost=70, SerializeBytes at 115 and 130, SerializeAlign at 80.
    The demand shipped first as a default-off switch, then won its tournament: armed alongside
    the schema emitter's matching read demand (Apple clang 21, -O3, schema bench, tournament-air
    and confirmation-air eras) the read rows swept with zero regressions — batch read +68%,
    rigidbody_at_rest read +244%, rigidbody_moving read +232%, inputpacket read +187%, testdata
    read +109%, confirmed in a second independent pass — so per the feature lifecycle the
    winner became unconditional code and the switch was deleted.
    The compressed-float and string bodies stay undemanded deliberately: their cost is the
    work, not the call, the same boundary serialize.c draws on its own read spine.

    The sibling ports' other lever — pinning the error edges cold (serialize.rs's #[cold]
    constructor) — was tried here as __builtin_expect on the macros' error branches, measured,
    and REJECTED: it left every cold-callsite refusal in place, and the cold blocks it created
    invited Apple clang's machine outliner to shred the write bodies into bl-called fragments
    (bits write -25%, packet read -21% at -O2, measured). Do not re-add it without measuring.

    MSVC spells the demand __forceinline; compilers with neither spelling fall back to the
    plain inline hint, and lose only the optimization.
*/
#if defined( _MSC_VER )
#define SERIALIZE_ALWAYS_INLINE __forceinline
#elif defined( __GNUC__ ) || defined( __clang__ )
#define SERIALIZE_ALWAYS_INLINE inline __attribute__(( always_inline ))
#else // #if defined( _MSC_VER )
#define SERIALIZE_ALWAYS_INLINE inline
#endif // #if defined( _MSC_VER )

/*
    SERIALIZE_BULK_COPY — how WriteBytes and ReadBytes move memory, spelled so the fortify capture
    can never touch it. Where _FORTIFY_SOURCE is armed (glibc honors it in C++ too, and
    some toolchains arm it by default; Darwin's capture fires for C, which is how
    serialize.c hit it), the string.h macros rewrite
    a plain memcpy call into __builtin___memcpy_chk before the compiler proper ever
    sees it, and the checked form rides LLVM's mid-pipeline as an opaque call. Late
    simplification folds the check away — the destination's object size is unknowable
    here, so it never checked anything — but the inliner prices the function before
    the fold, and WriteBytes sits exactly at that boundary: not on the demanded spine
    (see SERIALIZE_ALWAYS_INLINE above), so its body is costed call by call in every
    generated string and byte-array caller. clang and GCC spell the builtin, which
    lowers identically to memcpy but is never captured; MSVC never fortifies, so plain
    memcpy is already the same thing there. Semantics are byte-identical either way —
    only the mid-pipeline IR form changes. The always-inlined packer paths (WriteBits,
    FlushBits, ReadBits) keep their plain memcpy spelling: the demand makes inline
    pricing moot there.
*/
#if defined( __clang__ ) || defined( __GNUC__ )
#define SERIALIZE_BULK_COPY( dst, src, bytes ) __builtin_memcpy( ( dst ), ( src ), ( bytes ) )
#else // #if defined( __clang__ ) || defined( __GNUC__ )
#define SERIALIZE_BULK_COPY( dst, src, bytes ) ::memcpy( ( dst ), ( src ), ( bytes ) )
#endif // #if defined( __clang__ ) || defined( __GNUC__ )

#if !SERIALIZE_NO_FLOAT
/*
    SERIALIZE_FLOAT_FORCE_ROUND( x ) — pins a float intermediate to its rounded float32
    value, so no floating point contraction setting can fuse it into a neighboring
    operation. The compressed float quantization requires TWO distinct roundings on write
    and on read (STANDARD.md): the product must round to float32 before the following add.
    A plain float local suppresses only STATEMENT-LOCAL contraction (clang's default
    -ffp-contract=on); under cross-statement contraction (-ffp-contract=fast, which is
    GCC's default at every optimization level) the compiler fuses straight through the
    local, rounds once, and moves the wire bits by one ulp on any FMA target — measured
    on arm64 and on x86-64 with FMA. This macro is what makes the wire bits identical
    under every contraction mode, so they no longer depend on the consumer's compiler
    flags.

    The reference pair: on GCC and clang an empty asm with a register output operand makes
    the stored value opaque to the contraction pass at zero cost — the product and the add
    compile to separate rounded instructions with no memory traffic ("+w" is an FP/SIMD
    register on arm64, "+x" an XMM register on x86 when SSE is available). The "+x" form is
    selected only when __SSE__ is defined: on 32-bit x86 without SSE (the x87 default) there
    is no XMM register for the constraint to name. Everywhere else — MSVC, x86 without SSE,
    and GNU targets whose register class this header does not spell — the same property is
    emulated with a volatile store, which is correct on every compiler at the cost of a
    stack round-trip. (MSVC's /fp:precise does not contract, so the volatile slot there is
    belt on an uncontracted build; /fp:fast builds are held to the rounding by it.)

    It also pins an intermediate that would otherwise be carried wider than float32. On x87
    (FLT_EVAL_METHOD == 2) an unbarriered float expression can stay in extended precision
    across statements, so the compressed float's derived step count, its quantized code and
    its decoded value would all depend on the target's evaluation width. Every load-bearing
    intermediate in that arithmetic goes through this macro so the wire depends only on
    float32 roundings, which is what makes the x87 and SSE builds agree bit for bit.
*/
#if ( defined( __GNUC__ ) || defined( __clang__ ) ) && ( defined( __aarch64__ ) || defined( _M_ARM64 ) )
#define SERIALIZE_FLOAT_FORCE_ROUND( x ) __asm__ ( "" : "+w" ( x ) )
#elif ( defined( __GNUC__ ) || defined( __clang__ ) ) && defined( __SSE__ ) && ( defined( __x86_64__ ) || defined( __i386__ ) )
#define SERIALIZE_FLOAT_FORCE_ROUND( x ) __asm__ ( "" : "+x" ( x ) )
#else
#define SERIALIZE_FLOAT_FORCE_ROUND( x )                                                    \
    do                                                                                      \
    {                                                                                       \
        volatile float serialize_float_force_round_slot = ( x );                            \
        ( x ) = serialize_float_force_round_slot;                                           \
    }                                                                                       \
    while ( 0 )
#endif
#endif // !SERIALIZE_NO_FLOAT

#ifndef serialize_assert
#include <assert.h>
#define serialize_assert assert
#endif // #ifndef serialize_assert

// static_assert is C++11, and consumers vendor this header into pre-C++11 builds, so compile
// time invariants go through this macro: real static_assert (message included) from C++11 up
// and on MSVC (which ships static_assert in every language mode it supports), and a negative
// size array emulation before that — the message string is dropped, and the compile error
// points at the macro use site. the attribute silences unused-local-typedef warnings.
#if ( defined( __cplusplus ) && __cplusplus >= 201103L ) || defined( _MSC_VER )
#define serialize_static_assert( condition, message ) static_assert( condition, message )
#else // #if ( defined( __cplusplus ) && __cplusplus >= 201103L ) || defined( _MSC_VER )
#define serialize_static_assert_join2( a, b ) a##b
#define serialize_static_assert_join( a, b ) serialize_static_assert_join2( a, b )
#define serialize_static_assert( condition, message ) typedef char serialize_static_assert_join( serialize_static_assert_line_, __LINE__ )[ ( condition ) ? 1 : -1 ] __attribute__(( unused ))
#endif // #if ( defined( __cplusplus ) && __cplusplus >= 201103L ) || defined( _MSC_VER )

#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#if !defined(SERIALIZE_DEBUG) && !defined(SERIALIZE_RELEASE)
#if defined(NDEBUG)
#define SERIALIZE_RELEASE
#else
#define SERIALIZE_DEBUG
#endif
#elif defined(SERIALIZE_DEBUG) && defined(SERIALIZE_RELEASE)
#error Can only define one of debug & release
#endif

#if !defined(SERIALIZE_LITTLE_ENDIAN ) && !defined( SERIALIZE_BIG_ENDIAN )

  #ifdef __BYTE_ORDER__
    #if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      #define SERIALIZE_LITTLE_ENDIAN 1
    #elif __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
      #define SERIALIZE_BIG_ENDIAN 1
    #else
      #error Unknown machine endianness detected. User needs to define SERIALIZE_LITTLE_ENDIAN or SERIALIZE_BIG_ENDIAN.
    #endif // __BYTE_ORDER__

  // Detect with GLIBC's endian.h
  #elif defined(__GLIBC__)
    #include <endian.h>
    #if (__BYTE_ORDER == __LITTLE_ENDIAN)
      #define SERIALIZE_LITTLE_ENDIAN 1
    #elif (__BYTE_ORDER == __BIG_ENDIAN)
      #define SERIALIZE_BIG_ENDIAN 1
    #else
      #error Unknown machine endianness detected. User needs to define SERIALIZE_LITTLE_ENDIAN or SERIALIZE_BIG_ENDIAN.
    #endif // __BYTE_ORDER

  // Detect with _LITTLE_ENDIAN and _BIG_ENDIAN macro
  #elif defined(_LITTLE_ENDIAN) && !defined(_BIG_ENDIAN)
    #define SERIALIZE_LITTLE_ENDIAN 1
  #elif defined(_BIG_ENDIAN) && !defined(_LITTLE_ENDIAN)
    #define SERIALIZE_BIG_ENDIAN 1

  // Detect with architecture macros
  #elif    defined(__sparc)     || defined(__sparc__)                           \
        || defined(_POWER)      || defined(__powerpc__)                         \
        || defined(__ppc__)     || defined(__hpux)      || defined(__hppa)      \
        || defined(_MIPSEB)     || defined(_POWER)      || defined(__s390__)
    #define SERIALIZE_BIG_ENDIAN 1
  #elif    defined(__i386__)    || defined(__alpha__)   || defined(__ia64)      \
        || defined(__ia64__)    || defined(_M_IX86)     || defined(_M_IA64)     \
        || defined(_M_ALPHA)    || defined(__amd64)     || defined(__amd64__)   \
        || defined(_M_AMD64)    || defined(__x86_64)    || defined(__x86_64__)  \
        || defined(_M_X64)      || defined(__bfin__)    || defined(_M_ARM64)
    #define SERIALIZE_LITTLE_ENDIAN 1
  #elif defined(_MSC_VER) && defined(_M_ARM)
    #define SERIALIZE_LITTLE_ENDIAN 1
  #else
    #error Unknown machine endianness detected. User needs to define SERIALIZE_LITTLE_ENDIAN or SERIALIZE_BIG_ENDIAN.
  #endif
#endif

#ifndef SERIALIZE_LITTLE_ENDIAN
#define SERIALIZE_LITTLE_ENDIAN 0
#endif

#ifndef SERIALIZE_BIG_ENDIAN
#define SERIALIZE_BIG_ENDIAN 0
#endif

// implicit narrowing is a deliberate style inside this header. push/pop so the disabled
// warnings do not leak into code that includes it. note that code using the serialize_* macros
// compiles at the including file's warning state: disable 4127 and 4244 there if needed.
#ifdef _MSC_VER
#pragma warning( push )
#pragma warning( disable : 4127 )
#pragma warning( disable : 4244 )
#endif // #ifdef _MSC_VER

// everything the library itself needs. serialize.h is intentionally self contained:
// including it into a translation unit with no prior includes must compile.
#include <stdint.h>     // fixed width integer types
#include <stddef.h>     // size_t, NULL
#include <string.h>     // memcpy, memset, strlen
#if !SERIALIZE_NO_FLOAT
#include <math.h>       // ceil, floor
#endif // !SERIALIZE_NO_FLOAT

// 128 bit integer support.
//
// serialize::uint128_t and serialize::int128_t exist on every platform. Where the compiler
// provides native __int128 (gcc, clang, clang-cl) they are unsigned __int128 and __int128: the
// fastest representation. On compilers without it (pure MSVC), serialize defines the emulated
// pair below — serialize_uint128_t and serialize_int128_t, full 128 bit integer types with standard
// semantics — and announces them with the SERIALIZE_UINT128_DEFINED handshake macro. The two structs
// are one facility: one announce macro covers the pair, and copies are carried whole, never
// just one half.
//
// THE SHARING CONVENTION: single header libraries cannot include each other, so this definition
// block is carried, verbatim, by sibling projects under the same handshake (the fixed point
// library, and games built on these libraries). Whichever header is included first defines the
// pair; everyone after sees SERIALIZE_UINT128_DEFINED and aliases them, so the types are defined
// exactly once per translation unit instead of two or three times. The copies exist by design;
// the handshake makes them mutually exclusive per translation unit, and the differential tests
// against native __int128 in each C++ home are what keep every copy honest — drift fails loudly.
//
// The block is dual language: in C the types are bare POD structs of two uint64_t members,
// low half then high half, matching little endian layout and the wire order. C projects add
// their own function wrappers in their own tree. Everything else — constructors, the full
// operator surface, the explicit conversions — is C++ only, inside #ifdef __cplusplus.
//
// The C++ in this block must stay usable by pre-C++11 consumers: a vendored header does not get
// to choose the consumer's -std, and real consumers compile it at C++98/03 (clang accepts the
// declaration-only C++11 extensions here — `= default`, the explicit conversion operators to the
// 64 bit lanes — with a warning in those modes, but overload resolution before C++11 never
// SELECTS an explicit conversion operator, so every conversion the library performs routes
// through C++98 constructs: converting constructors). CI compiles and runs the tests at
// -std=c++03 to hold this.
//
// Semantics match native __int128 exactly, with documented choices where native has none:
// shift counts outside [0,127] yield zero (all sign bits for the signed arithmetic right
// shift; native shifts by 128 or more are undefined behavior), and signed INT128_MIN over -1
// wraps to INT128_MIN, the bit pattern native hardware produces.
//
// DIVISION OR MODULO BY ZERO IS UNDEFINED. Do not do it. It is undefined for native
// __int128 too — C++ says so, and the hardware disagrees with itself: measured, arm64
// returns zero for x / 0 but returns the DIVIDEND for x % 0, while x86-64 IDIV/DIV raises a
// hardware exception and terminates. There is therefore no portable behavior available to
// match, and any value this block returned would be a divergence from somewhere.
// What the block guarantees is only that it is TOTAL — it returns zero quotient and zero
// remainder rather than trapping, so a caller's mistake cannot crash a process and the block
// keeps its no-assert-dependency design. That is an implementation detail, not a contract:
// callers may not rely on it, and the differential test against native deliberately excludes
// zero divisors, because agreement there is not a property either side can promise.
//
// When tests are enabled the pair is defined even where native __int128 exists, so the test
// suite can prove the emulation agrees with native operator by operator and produces byte
// identical wire.

#if !defined( SERIALIZE_UINT128_DEFINED ) && ( !defined( __SIZEOF_INT128__ ) || ( defined( SERIALIZE_ENABLE_TESTS ) && SERIALIZE_ENABLE_TESTS ) )

#ifdef __cplusplus
struct serialize_int128_t;      // forward declaration for the bit preserving converting constructor below
#endif

typedef struct serialize_uint128_t
{
    uint64_t lo;            ///< the low 64 bits. first, matching the little endian layout and the wire order
    uint64_t hi;            ///< the high 64 bits

#ifdef __cplusplus

    serialize_uint128_t() = default;

    // construction mirrors native conversion to unsigned __int128 exactly: unsigned sources zero
    // extend, signed sources sign extend (a negative value wraps modulo 2^128, so the high lane
    // fills with ones). one constructor per standard integer type keeps every call an exact match
    // after integer promotion — a lone uint64_t constructor would zero extend negative int64
    // values where native sign extends, silently diverging the wire between representations.

    serialize_uint128_t( int value )                : lo( uint64_t( int64_t( value ) ) ), hi( ( value < 0 ) ? 0xFFFFFFFFFFFFFFFFULL : 0 ) {}
    serialize_uint128_t( long value )               : lo( uint64_t( int64_t( value ) ) ), hi( ( value < 0 ) ? 0xFFFFFFFFFFFFFFFFULL : 0 ) {}
    serialize_uint128_t( long long value )          : lo( uint64_t( int64_t( value ) ) ), hi( ( value < 0 ) ? 0xFFFFFFFFFFFFFFFFULL : 0 ) {}
    serialize_uint128_t( unsigned int value )       : lo( value ), hi( 0 ) {}
    serialize_uint128_t( unsigned long value )      : lo( value ), hi( 0 ) {}
    serialize_uint128_t( unsigned long long value ) : lo( value ), hi( 0 ) {}

    // bit preserving conversion from the signed type, defined inline after serialize_int128_t below.
    // this is a converting CONSTRUCTOR, not a conversion operator on serialize_int128_t, on purpose:
    // explicit conversion operators are C++11, and consumers vendor this header into pre-C++11
    // builds where a functional-style cast through one does not compile (overload resolution never
    // considers explicit conversion functions before C++11). an explicit converting constructor is
    // C++98 and behaves identically at every cast site.
    explicit serialize_uint128_t( serialize_int128_t value );

    explicit operator uint64_t () const
    {
        return lo;
    }

    bool operator == ( serialize_uint128_t other ) const
    {
        return lo == other.lo && hi == other.hi;
    }

    bool operator != ( serialize_uint128_t other ) const
    {
        return ! ( *this == other );
    }

    bool operator < ( serialize_uint128_t other ) const
    {
        return ( hi != other.hi ) ? ( hi < other.hi ) : ( lo < other.lo );
    }

    bool operator > ( serialize_uint128_t other ) const
    {
        return other < *this;
    }

    bool operator <= ( serialize_uint128_t other ) const
    {
        return ! ( other < *this );
    }

    bool operator >= ( serialize_uint128_t other ) const
    {
        return ! ( *this < other );
    }

    serialize_uint128_t operator ~ () const
    {
        serialize_uint128_t result( 0 );
        result.lo = ~lo;
        result.hi = ~hi;
        return result;
    }

    serialize_uint128_t operator & ( serialize_uint128_t other ) const
    {
        serialize_uint128_t result( 0 );
        result.lo = lo & other.lo;
        result.hi = hi & other.hi;
        return result;
    }

    serialize_uint128_t operator | ( serialize_uint128_t other ) const
    {
        serialize_uint128_t result( 0 );
        result.lo = lo | other.lo;
        result.hi = hi | other.hi;
        return result;
    }

    serialize_uint128_t operator ^ ( serialize_uint128_t other ) const
    {
        serialize_uint128_t result( 0 );
        result.lo = lo ^ other.lo;
        result.hi = hi ^ other.hi;
        return result;
    }

    serialize_uint128_t operator << ( int shift ) const
    {
        // shifting a uint64 lane by 64 is undefined behavior, so the half boundary is an explicit
        // branch. shift counts outside [0,127] yield zero, documented above.
        serialize_uint128_t result( 0 );
        if ( shift == 0 )
        {
            result = *this;
        }
        else if ( shift > 0 && shift < 64 )
        {
            result.hi = ( hi << shift ) | ( lo >> ( 64 - shift ) );
            result.lo = lo << shift;
        }
        else if ( shift >= 64 && shift < 128 )
        {
            result.hi = lo << ( shift - 64 );
            result.lo = 0;
        }
        return result;
    }

    serialize_uint128_t operator >> ( int shift ) const
    {
        // shifting a uint64 lane by 64 is undefined behavior, so the half boundary is an explicit
        // branch. shift counts outside [0,127] yield zero, documented above.
        serialize_uint128_t result( 0 );
        if ( shift == 0 )
        {
            result = *this;
        }
        else if ( shift > 0 && shift < 64 )
        {
            result.lo = ( lo >> shift ) | ( hi << ( 64 - shift ) );
            result.hi = hi >> shift;
        }
        else if ( shift >= 64 && shift < 128 )
        {
            result.lo = hi >> ( shift - 64 );
            result.hi = 0;
        }
        return result;
    }

    serialize_uint128_t operator + ( serialize_uint128_t other ) const
    {
        serialize_uint128_t result( 0 );
        result.lo = lo + other.lo;
        result.hi = hi + other.hi + ( ( result.lo < lo ) ? 1 : 0 );         // carry out of the low lane
        return result;
    }

    serialize_uint128_t operator - ( serialize_uint128_t other ) const
    {
        serialize_uint128_t result( 0 );
        result.lo = lo - other.lo;
        result.hi = hi - other.hi - ( ( lo < other.lo ) ? 1 : 0 );          // borrow out of the low lane
        return result;
    }

    serialize_uint128_t operator * ( serialize_uint128_t other ) const
    {
        // schoolbook multiplication in 32 bit limbs over the uint64 lanes: the low 64 x 64 product
        // is computed exactly, then the cross products fold into the high lane modulo 2^64
        const uint64_t a_low = lo & 0xFFFFFFFFULL;
        const uint64_t a_high = lo >> 32;
        const uint64_t b_low = other.lo & 0xFFFFFFFFULL;
        const uint64_t b_high = other.lo >> 32;

        const uint64_t product_ll = a_low * b_low;
        const uint64_t product_lh = a_low * b_high;
        const uint64_t product_hl = a_high * b_low;
        const uint64_t product_hh = a_high * b_high;

        const uint64_t carry = ( ( product_ll >> 32 ) + ( product_lh & 0xFFFFFFFFULL ) + ( product_hl & 0xFFFFFFFFULL ) ) >> 32;

        serialize_uint128_t result( 0 );
        // lo * other.lo is already exact modulo 2^64; reassembling it from the 32 bit cross
        // limbs (product_ll + (product_lh << 32) + (product_hl << 32)) miscompiles under MSVC
        // 19.52 /O2 when one factor is a power of two and the other spans both 32 bit halves.
        result.lo = lo * other.lo;
        result.hi = product_hh + ( product_lh >> 32 ) + ( product_hl >> 32 ) + carry;
        result.hi += lo * other.hi + hi * other.lo;
        return result;
    }

    static void DivMod( serialize_uint128_t dividend, serialize_uint128_t divisor, serialize_uint128_t & quotient, serialize_uint128_t & remainder )
    {
        // shift subtract long division. division by zero is UNDEFINED (documented above) — this
        // returns zero quotient and zero remainder only to stay TOTAL, since the block has no
        // assert dependency by design. Not a contract; callers may not rely on the value.
        quotient = serialize_uint128_t( 0 );
        remainder = serialize_uint128_t( 0 );
        if ( divisor == serialize_uint128_t( 0 ) )
        {
            return;
        }
        if ( dividend.hi == 0 && divisor.hi == 0 )
        {
            quotient = serialize_uint128_t( dividend.lo / divisor.lo );
            remainder = serialize_uint128_t( dividend.lo % divisor.lo );
            return;
        }
        for ( int i = 127; i >= 0; i-- )
        {
            remainder = remainder << 1;
            remainder.lo |= ( dividend >> i ).lo & 1;
            if ( remainder >= divisor )
            {
                remainder = remainder - divisor;
                quotient = quotient | ( serialize_uint128_t( 1 ) << i );
            }
        }
    }

    serialize_uint128_t operator / ( serialize_uint128_t other ) const
    {
        serialize_uint128_t quotient( 0 );
        serialize_uint128_t remainder( 0 );
        DivMod( *this, other, quotient, remainder );
        return quotient;
    }

    serialize_uint128_t operator % ( serialize_uint128_t other ) const
    {
        serialize_uint128_t quotient( 0 );
        serialize_uint128_t remainder( 0 );
        DivMod( *this, other, quotient, remainder );
        return remainder;
    }

    serialize_uint128_t operator + () const
    {
        return *this;
    }

    serialize_uint128_t operator - () const
    {
        return serialize_uint128_t( 0 ) - *this;
    }

    serialize_uint128_t & operator += ( serialize_uint128_t other ) { *this = *this + other; return *this; }
    serialize_uint128_t & operator -= ( serialize_uint128_t other ) { *this = *this - other; return *this; }
    serialize_uint128_t & operator *= ( serialize_uint128_t other ) { *this = *this * other; return *this; }
    serialize_uint128_t & operator /= ( serialize_uint128_t other ) { *this = *this / other; return *this; }
    serialize_uint128_t & operator %= ( serialize_uint128_t other ) { *this = *this % other; return *this; }
    serialize_uint128_t & operator &= ( serialize_uint128_t other ) { *this = *this & other; return *this; }
    serialize_uint128_t & operator |= ( serialize_uint128_t other ) { *this = *this | other; return *this; }
    serialize_uint128_t & operator ^= ( serialize_uint128_t other ) { *this = *this ^ other; return *this; }
    serialize_uint128_t & operator <<= ( int shift )          { *this = *this << shift; return *this; }
    serialize_uint128_t & operator >>= ( int shift )          { *this = *this >> shift; return *this; }

    serialize_uint128_t & operator ++ ()
    {
        *this = *this + serialize_uint128_t( 1 );
        return *this;
    }

    serialize_uint128_t operator ++ ( int )
    {
        serialize_uint128_t before = *this;
        ++( *this );
        return before;
    }

    serialize_uint128_t & operator -- ()
    {
        *this = *this - serialize_uint128_t( 1 );
        return *this;
    }

    serialize_uint128_t operator -- ( int )
    {
        serialize_uint128_t before = *this;
        --( *this );
        return before;
    }

#endif // #ifdef __cplusplus

} serialize_uint128_t;

/**
    The emulated signed 128 bit integer: a thin two's complement layer over the unsigned lanes.
    Addition, subtraction, multiplication and the bitwise operators produce the same bit patterns
    as the unsigned type (two's complement), so they delegate to it instead of duplicating the
    arithmetic. The signed specific pieces are the comparisons (the high lane compares signed),
    operator>> (ARITHMETIC shift: vacated bits fill with the sign), division and modulo (sign
    extraction, unsigned divmod on the magnitudes, sign application — C++ truncation toward zero
    with the remainder sign following the dividend), unary minus, the sign extending int64_t
    constructor, and the bit preserving conversions to and from the unsigned type.
    Documented choices where native has none: shift counts outside [0,127] yield zero for <<
    and all sign bits for >> (the limit of shifting further); and the one overflowing division,
    INT128_MIN over -1, wraps to INT128_MIN quotient and zero remainder — the same bit pattern
    native two's complement hardware produces.
    Division or modulo by zero is UNDEFINED, as it is for native __int128 — see the block comment
    on serialize_uint128_t. This type stays total and returns zero rather than trapping, which is
    an implementation detail and not a contract.
    This struct is part of the serialize_uint128_t definition block above and is carried with it: the
    two types are one facility, announced together by the single SERIALIZE_UINT128_DEFINED handshake
    macro and defined exactly once per translation unit. Copies in sibling projects carry the
    whole pair, never just one half.
 */

typedef struct serialize_int128_t
{
    uint64_t lo;            ///< the low 64 bits. first, matching the little endian layout and the wire order
    uint64_t hi;            ///< the high 64 bits. the top bit is the sign

#ifdef __cplusplus

    serialize_int128_t() = default;

    // construction mirrors native conversion to __int128 exactly: signed sources sign extend,
    // unsigned sources zero extend (any uint64 is below 2^127, so the conversion is value
    // preserving with a zero high lane). one constructor per standard integer type keeps every
    // call an exact match after integer promotion — a lone int64_t constructor would wrap large
    // uint64 values negative where native keeps them positive, silently diverging the wire
    // between representations.

    serialize_int128_t( int value )                : lo( uint64_t( int64_t( value ) ) ), hi( ( value < 0 ) ? 0xFFFFFFFFFFFFFFFFULL : 0 ) {}
    serialize_int128_t( long value )               : lo( uint64_t( int64_t( value ) ) ), hi( ( value < 0 ) ? 0xFFFFFFFFFFFFFFFFULL : 0 ) {}
    serialize_int128_t( long long value )          : lo( uint64_t( int64_t( value ) ) ), hi( ( value < 0 ) ? 0xFFFFFFFFFFFFFFFFULL : 0 ) {}
    serialize_int128_t( unsigned int value )       : lo( value ), hi( 0 ) {}
    serialize_int128_t( unsigned long value )      : lo( value ), hi( 0 ) {}
    serialize_int128_t( unsigned long long value ) : lo( value ), hi( 0 ) {}

    explicit serialize_int128_t( serialize_uint128_t value ) : lo( value.lo ), hi( value.hi ) {}        // bit preserving

    // the bit preserving conversion in the other direction is the explicit
    // serialize_uint128_t( serialize_int128_t ) constructor, declared on the unsigned type and
    // defined after this struct — a constructor rather than a C++11 explicit conversion operator
    // so serialize_uint128_t( signed_value ) compiles in pre-C++11 consumers too

    explicit operator int64_t () const
    {
        return int64_t( lo );               // the low lane, wrapping two's complement like a native narrowing conversion
    }

    bool IsNegative() const
    {
        return ( hi >> 63 ) != 0;
    }

    bool operator == ( serialize_int128_t other ) const
    {
        return lo == other.lo && hi == other.hi;
    }

    bool operator != ( serialize_int128_t other ) const
    {
        return ! ( *this == other );
    }

    bool operator < ( serialize_int128_t other ) const
    {
        // signed ordering: the high lanes compare signed, the low lanes break ties unsigned
        if ( hi != other.hi )
        {
            return int64_t( hi ) < int64_t( other.hi );
        }
        return lo < other.lo;
    }

    bool operator > ( serialize_int128_t other ) const
    {
        return other < *this;
    }

    bool operator <= ( serialize_int128_t other ) const
    {
        return ! ( other < *this );
    }

    bool operator >= ( serialize_int128_t other ) const
    {
        return ! ( *this < other );
    }

    // two's complement: addition, subtraction, multiplication and the bitwise operators are the
    // same bit patterns as unsigned, so they delegate to the unsigned type. signed overflow wraps
    // by construction, exactly like the underlying hardware.

    serialize_int128_t operator + ( serialize_int128_t other ) const { return serialize_int128_t( serialize_uint128_t( *this ) + serialize_uint128_t( other ) ); }
    serialize_int128_t operator - ( serialize_int128_t other ) const { return serialize_int128_t( serialize_uint128_t( *this ) - serialize_uint128_t( other ) ); }
    serialize_int128_t operator * ( serialize_int128_t other ) const { return serialize_int128_t( serialize_uint128_t( *this ) * serialize_uint128_t( other ) ); }

    serialize_int128_t operator ~ () const                     { return serialize_int128_t( ~serialize_uint128_t( *this ) ); }
    serialize_int128_t operator & ( serialize_int128_t other ) const { return serialize_int128_t( serialize_uint128_t( *this ) & serialize_uint128_t( other ) ); }
    serialize_int128_t operator | ( serialize_int128_t other ) const { return serialize_int128_t( serialize_uint128_t( *this ) | serialize_uint128_t( other ) ); }
    serialize_int128_t operator ^ ( serialize_int128_t other ) const { return serialize_int128_t( serialize_uint128_t( *this ) ^ serialize_uint128_t( other ) ); }

    serialize_int128_t operator << ( int shift ) const
    {
        // a logical shift of the bit pattern, matching what native two's complement hardware does.
        // shift counts outside [0,127] yield zero, matching the unsigned type
        return serialize_int128_t( serialize_uint128_t( *this ) << shift );
    }

    serialize_int128_t operator >> ( int shift ) const
    {
        // ARITHMETIC shift right: the vacated high bits fill with the sign. shift counts outside
        // [0,127] yield all sign bits — 0 for non negative values, -1 for negative ones — which is
        // the limit of shifting further, documented above
        if ( shift < 0 || shift >= 128 )
        {
            return IsNegative() ? serialize_int128_t( -1 ) : serialize_int128_t( 0 );
        }
        serialize_uint128_t result = serialize_uint128_t( *this ) >> shift;
        if ( IsNegative() && shift > 0 )
        {
            result = result | ( ~serialize_uint128_t( 0 ) << ( 128 - shift ) );
        }
        return serialize_int128_t( result );
    }

    serialize_int128_t operator + () const
    {
        return *this;
    }

    serialize_int128_t operator - () const
    {
        return serialize_int128_t( -serialize_uint128_t( *this ) );                 // two's complement negation. -INT128_MIN wraps to itself, like native
    }

    static void DivMod( serialize_int128_t dividend, serialize_int128_t divisor, serialize_int128_t & quotient, serialize_int128_t & remainder )
    {
        // sign extraction, unsigned shift subtract division on the magnitudes, then sign
        // application: C++ semantics, truncation toward zero with the remainder sign following
        // the dividend. the documented edge choices live in the comment block above.
        const bool dividend_negative = dividend.IsNegative();
        const bool divisor_negative = divisor.IsNegative();
        const serialize_uint128_t dividend_magnitude = dividend_negative ? -serialize_uint128_t( dividend ) : serialize_uint128_t( dividend );
        const serialize_uint128_t divisor_magnitude = divisor_negative ? -serialize_uint128_t( divisor ) : serialize_uint128_t( divisor );
        serialize_uint128_t unsigned_quotient( 0 );
        serialize_uint128_t unsigned_remainder( 0 );
        serialize_uint128_t::DivMod( dividend_magnitude, divisor_magnitude, unsigned_quotient, unsigned_remainder );
        quotient = serialize_int128_t( ( dividend_negative != divisor_negative ) ? -unsigned_quotient : unsigned_quotient );
        remainder = serialize_int128_t( dividend_negative ? -unsigned_remainder : unsigned_remainder );
    }

    serialize_int128_t operator / ( serialize_int128_t other ) const
    {
        serialize_int128_t quotient( 0 );
        serialize_int128_t remainder( 0 );
        DivMod( *this, other, quotient, remainder );
        return quotient;
    }

    serialize_int128_t operator % ( serialize_int128_t other ) const
    {
        serialize_int128_t quotient( 0 );
        serialize_int128_t remainder( 0 );
        DivMod( *this, other, quotient, remainder );
        return remainder;
    }

    serialize_int128_t & operator += ( serialize_int128_t other ) { *this = *this + other; return *this; }
    serialize_int128_t & operator -= ( serialize_int128_t other ) { *this = *this - other; return *this; }
    serialize_int128_t & operator *= ( serialize_int128_t other ) { *this = *this * other; return *this; }
    serialize_int128_t & operator /= ( serialize_int128_t other ) { *this = *this / other; return *this; }
    serialize_int128_t & operator %= ( serialize_int128_t other ) { *this = *this % other; return *this; }
    serialize_int128_t & operator &= ( serialize_int128_t other ) { *this = *this & other; return *this; }
    serialize_int128_t & operator |= ( serialize_int128_t other ) { *this = *this | other; return *this; }
    serialize_int128_t & operator ^= ( serialize_int128_t other ) { *this = *this ^ other; return *this; }
    serialize_int128_t & operator <<= ( int shift )         { *this = *this << shift; return *this; }
    serialize_int128_t & operator >>= ( int shift )         { *this = *this >> shift; return *this; }

    serialize_int128_t & operator ++ ()
    {
        *this = *this + serialize_int128_t( 1 );
        return *this;
    }

    serialize_int128_t operator ++ ( int )
    {
        serialize_int128_t before = *this;
        ++( *this );
        return before;
    }

    serialize_int128_t & operator -- ()
    {
        *this = *this - serialize_int128_t( 1 );
        return *this;
    }

    serialize_int128_t operator -- ( int )
    {
        serialize_int128_t before = *this;
        --( *this );
        return before;
    }

#endif // #ifdef __cplusplus

} serialize_int128_t;

#ifdef __cplusplus

// the bit preserving signed to unsigned conversion declared inside serialize_uint128_t above,
// defined here where serialize_int128_t is complete
inline serialize_uint128_t::serialize_uint128_t( serialize_int128_t value ) : lo( value.lo ), hi( value.hi ) {}

#endif // #ifdef __cplusplus

#define SERIALIZE_UINT128_DEFINED 1

#endif // #if !defined( SERIALIZE_UINT128_DEFINED ) && ( !defined( __SIZEOF_INT128__ ) || ( defined( SERIALIZE_ENABLE_TESTS ) && SERIALIZE_ENABLE_TESTS ) )

namespace serialize
{
#if defined(__SIZEOF_INT128__)

    /**
        Native 128 bit integer types, where the compiler provides them (gcc, clang, clang-cl).
        int128_t is the storage type for wide fixed point (Q112.16 and friends). uint128_t is the 128 bit wire interchange type. On compilers without __int128 both fall back to the emulated pair below, so serialize::int128_t and serialize::uint128_t exist on every platform.
        __extension__ keeps -Wpedantic quiet: __int128 is a language extension.
     */

    __extension__ typedef          __int128  int128_t;
    __extension__ typedef unsigned __int128 uint128_t;

#else // #if defined(__SIZEOF_INT128__)

    /**
        The 128 bit integer types on compilers without native __int128: the emulated ::serialize_uint128_t and ::serialize_int128_t pair.
        See the comment block on serialize_uint128_t above for the sharing convention between projects.
     */

    typedef ::serialize_int128_t   int128_t;
    typedef ::serialize_uint128_t uint128_t;

#endif // #if defined(__SIZEOF_INT128__)

    /**
        Calculates the population count of an unsigned 64 bit integer at compile time.
        Population count is the number of bits in the integer that set to 1.
        See "Hacker's Delight" and http://www.hackersdelight.org/hdcodetxt/popArrayHS.c.txt
        @see serialize::Log2
        @see serialize::BitsRequired
     */

    template <uint64_t x> struct PopCount
    {
        static const uint64_t a = x - ( ( x >> 1 )       & 0x5555555555555555ULL );
        static const uint64_t b =   ( ( ( a >> 2 )       & 0x3333333333333333ULL ) + ( a & 0x3333333333333333ULL ) );
        static const uint64_t c =   ( ( ( b >> 4 ) + b ) & 0x0f0f0f0f0f0f0f0fULL );
        static const uint64_t d =   c + ( c >> 8 );
        static const uint64_t e =   d + ( d >> 16 );
        static const uint64_t f =   e + ( e >> 32 );

        static const uint32_t result = uint32_t( f & 0x0000007f );
    };

    /**
        Calculates the log 2 of an unsigned 64 bit integer at compile time.
        @see serialize::Log2
        @see serialize::BitsRequired
     */

    template <uint64_t x> struct Log2
    {
        static const uint64_t a = x | ( x >> 1 );
        static const uint64_t b = a | ( a >> 2 );
        static const uint64_t c = b | ( b >> 4 );
        static const uint64_t d = c | ( c >> 8 );
        static const uint64_t e = d | ( d >> 16 );
        static const uint64_t f = e | ( e >> 32 );
        static const uint64_t g = f >> 1;

        static const uint32_t result = PopCount<g>::result;
    };

    /**
        Calculates the number of bits required to serialize an integer value in [min,max] at compile time.
        The subtraction is performed in the unsigned domain, so ranges wider than 32 bits keep their high bits.
        @see Log2
        @see PopCount
        @see serialize::BitsRequired64
     */

    template <int64_t min, int64_t max> struct BitsRequired
    {
        static const uint32_t result = ( min == max ) ? 0 : uint32_t( Log2<uint64_t(max)-uint64_t(min)>::result + 1 );
    };

    /**
        Calculates the number of bits needed to represent an unsigned 64 bit integer at compile time.
        This is floor( log2( x ) ) + 1, and zero for an input of zero.
        @see serialize::BitsRequired64
     */

    template <uint64_t x> struct BitCount64
    {
        static const int result = 1 + BitCount64< ( x >> 1 ) >::result;
    };

    template <> struct BitCount64<0>
    {
        static const int result = 0;
    };

    /**
        Calculates the number of bits required to serialize a 64 bit integer value in [min,max] at compile time.
        The subtraction is performed in the unsigned domain, so ranges wider than 2^63 work.
        @see serialize::BitsRequired
        @see serialize::bits_required64
     */

    template <uint64_t min, uint64_t max> struct BitsRequired64
    {
        static const int result = BitCount64< max - min >::result;
    };

#if defined(__SIZEOF_INT128__)

    /**
        Calculates the number of bits needed to represent an unsigned 128 bit integer at compile time.
        This is floor( log2( x ) ) + 1, and zero for an input of zero.
        @see serialize::BitsRequired128
     */

    template <uint128_t x> struct BitCount128
    {
        static const int result = 1 + BitCount128< ( x >> 1 ) >::result;
    };

    template <> struct BitCount128<0>
    {
        static const int result = 0;
    };

    /**
        Calculates the number of bits required to serialize a 128 bit integer value in [min,max] at compile time.
        The subtraction is performed in the unsigned domain, so ranges wider than 2^127 work.
        @see serialize::BitsRequired64
     */

    template <uint128_t min, uint128_t max> struct BitsRequired128
    {
        static const int result = BitCount128< max - min >::result;
    };

#endif // #if defined(__SIZEOF_INT128__)

    /**
        Calculates the population count of an unsigned 32 bit integer.
        The population count is the number of bits in the integer set to 1.
        @param x The input integer value.
        @returns The number of bits set to 1 in the input value.
     */

    inline uint32_t popcount( uint32_t x )
    {
#ifdef __GNUC__
        return static_cast<uint32_t>( __builtin_popcount( x ) );
#else // #ifdef __GNUC__
        const uint32_t a = x - ( ( x >> 1 )       & 0x55555555 );
        const uint32_t b =   ( ( ( a >> 2 )       & 0x33333333 ) + ( a & 0x33333333 ) );
        const uint32_t c =   ( ( ( b >> 4 ) + b ) & 0x0f0f0f0f );
        const uint32_t d =   c + ( c >> 8 );
        const uint32_t e =   d + ( d >> 16 );
        const uint32_t result = e & 0x0000003f;
        return result;
#endif // #ifdef __GNUC__
    }

    /**
        Calculates the log base 2 of an unsigned 32 bit integer.
        @param x The input integer value.
        @returns The log base 2 of the input.
     */

    inline uint32_t log2( uint32_t x )
    {
        const uint32_t a = x | ( x >> 1 );
        const uint32_t b = a | ( a >> 2 );
        const uint32_t c = b | ( b >> 4 );
        const uint32_t d = c | ( c >> 8 );
        const uint32_t e = d | ( d >> 16 );
        const uint32_t f = e >> 1;
        return popcount( f );
    }

    /**
        Calculates the number of bits required to serialize an integer in range [min,max].
        @param min The minimum value.
        @param max The maximum value.
        @returns The number of bits required to serialize the integer.
     */

    inline int bits_required( uint32_t min, uint32_t max )
    {
#ifdef __GNUC__
        return ( min == max ) ? 0 : 32 - __builtin_clz( max - min );
#else // #ifdef __GNUC__
        return ( min == max ) ? 0 : log2( max - min ) + 1;
#endif // #ifdef __GNUC__
    }

    /**
        Calculates the number of bits required to serialize a 64 bit integer in range [min,max].
        @param min The minimum value.
        @param max The maximum value.
        @returns The number of bits required to serialize the integer in [0,64].
     */

    inline int bits_required64( uint64_t min, uint64_t max )
    {
        if ( min == max )
        {
            return 0;
        }
        // subtract in the unsigned domain: max - min overflows signed arithmetic when the range is wider than 2^63
        const uint64_t diff = max - min;
#ifdef __GNUC__
        return 64 - __builtin_clzll( diff );
#else // #ifdef __GNUC__
        const uint32_t high = uint32_t( diff >> 32 );
        return high ? ( 32 + bits_required( 0, high ) ) : bits_required( 0, uint32_t( diff ) );
#endif // #ifdef __GNUC__
    }

    /**
        Calculates the number of bits required to serialize a 128 bit integer in range [min,max].
        The subtraction is performed in the unsigned domain, so ranges wider than 2^127 work.
        Unlike the compile time serialize::BitsRequired128, which needs native __int128 as a non type
        template parameter, this runs on every platform: the emulated pair supports every operation
        it uses, so the 128 bit ranged codec works on pure MSVC too.
        @param min The minimum value.
        @param max The maximum value.
        @returns The number of bits required to serialize the integer in [0,128].
     */

    inline int bits_required128( uint128_t min, uint128_t max )
    {
        if ( min == max )
        {
            return 0;
        }
        // subtract in the unsigned domain: max - min overflows signed arithmetic when the range is wider than 2^127
        const uint128_t diff = max - min;
        const uint64_t high = uint64_t( diff >> 64 );
        return high ? ( 64 + bits_required64( 0, high ) ) : bits_required64( 0, uint64_t( diff ) );
    }

    /**
        A decoded value on its way back into the caller's own variable, which may be narrower or of the other signedness.
        The serialize macros decode into a fixed width temporary and assign it to the caller's variable. That conversion was implicit, which -Wconversion and -Wsign-conversion report at every call site of the macro. `value = serialize::decoded( x );` is the same conversion with the cast spelled in one place, to whatever type the destination is, including a bit field. It compiles to the same code.
     */

    template <typename U> struct DecodedValue
    {
        U value;
        explicit SERIALIZE_ALWAYS_INLINE DecodedValue( U in ) : value( in ) {}
        template <typename T> SERIALIZE_ALWAYS_INLINE operator T() const { return static_cast<T>( value ); }
    };

    template <typename U> SERIALIZE_ALWAYS_INLINE DecodedValue<U> decoded( U value )
    {
        return DecodedValue<U>( value );
    }

    /**
        Spell a conversion the serialize macros perform on their arguments.
        The macros narrow caller arguments to the wire type at the call site, which -Wconversion and -Wsign-conversion would otherwise report there. A direct cast to the destination type also trips -Wuseless-cast when the argument already has that type, so the conversion goes through this template instead.
     */

    template <typename T, typename U> inline T converted( U value )
    {
        return static_cast<T>( value );
    }

    /**
        Spell a pointer reinterpretation the serialize macros perform on their arguments, for the same reason as converted: a direct cast to the destination type trips -Wuseless-cast when the argument already has that type.
     */

    template <typename T, typename U> inline T reinterpreted( U value )
    {
        return reinterpret_cast<T>( value );
    }

#if ( defined( __cplusplus ) && __cplusplus >= 201103L ) || defined( _MSC_VER )
    // the literal nullptr, which reinterpret_cast does not take: a zero-length block may be passed as nullptr
    template <typename T> inline T reinterpreted( decltype( nullptr ) )
    {
        return static_cast<T>( nullptr );
    }
#endif

    /**
        Does a decoded value survive the trip into the caller's destination type?
        On read, the ranged macros check this before assigning, so a value the destination cannot hold is refused and the destination is left unchanged. The destination type is named by an empty tag, so the check never touches the destination itself, which has not been read yet.
     */

    template <typename T> struct RemoveReference { typedef T type; };
    template <typename T> struct RemoveReference<T&> { typedef T type; };

    template <typename T> struct DecodedDestination {};

    struct DecodedSignedDestination {};
    struct DecodedUnsignedDestination {};
    template <typename T> struct DecodedDestinationTag { typedef DecodedSignedDestination type; };
    template <> struct DecodedDestinationTag<unsigned char> { typedef DecodedUnsignedDestination type; };
    template <> struct DecodedDestinationTag<unsigned short> { typedef DecodedUnsignedDestination type; };
    template <> struct DecodedDestinationTag<unsigned int> { typedef DecodedUnsignedDestination type; };
    template <> struct DecodedDestinationTag<unsigned long> { typedef DecodedUnsignedDestination type; };
    template <> struct DecodedDestinationTag<unsigned long long> { typedef DecodedUnsignedDestination type; };
    template <> struct DecodedDestinationTag<bool> { typedef DecodedUnsignedDestination type; };
    template <> struct DecodedDestinationTag<uint128_t> { typedef DecodedUnsignedDestination type; };

    template <typename T, typename W> inline bool decoded_destination_sign_matches( W decoded_value, T candidate, DecodedSignedDestination )
    {
        return ( decoded_value < converted<W>( 0 ) ) == ( candidate < converted<T>( 0 ) );
    }

    template <typename T, typename W> inline bool decoded_destination_sign_matches( W decoded_value, T candidate, DecodedUnsignedDestination )
    {
        (void) candidate;
        return !( decoded_value < converted<W>( 0 ) );
    }

    template <typename T, typename W> inline bool decoded_fits_destination_typed( W decoded_value, DecodedDestination<T> )
    {
        const T candidate = converted<T>( decoded_value );
        if ( converted<W>( candidate ) != decoded_value )
        {
            return false;
        }
        return decoded_destination_sign_matches( decoded_value, candidate, typename DecodedDestinationTag<T>::type() );
    }

    // Before C++11 there is no decltype, so the destination type is recovered from the lvalue without evaluating
    // it: the argument of a call inside sizeof is unevaluated, so the not-yet-read destination is never read or
    // bound to a reference. Each destination type selects an overload with a distinct array size, and that size
    // maps back to the type. An enum destination selects the overload of the type it promotes to.

    char (&decoded_destination_probe( bool ))[1];
    char (&decoded_destination_probe( char ))[2];
    char (&decoded_destination_probe( signed char ))[3];
    char (&decoded_destination_probe( unsigned char ))[4];
    char (&decoded_destination_probe( short ))[5];
    char (&decoded_destination_probe( unsigned short ))[6];
    char (&decoded_destination_probe( int ))[7];
    char (&decoded_destination_probe( unsigned int ))[8];
    char (&decoded_destination_probe( long ))[9];
    char (&decoded_destination_probe( unsigned long ))[10];
    char (&decoded_destination_probe( long long ))[11];
    char (&decoded_destination_probe( unsigned long long ))[12];
    char (&decoded_destination_probe( int128_t ))[13];
    char (&decoded_destination_probe( uint128_t ))[14];

    template <size_t N> struct DecodedDestinationFromIndex;

    template <> struct DecodedDestinationFromIndex<1>  { typedef bool type; };
    template <> struct DecodedDestinationFromIndex<2>  { typedef char type; };
    template <> struct DecodedDestinationFromIndex<3>  { typedef signed char type; };
    template <> struct DecodedDestinationFromIndex<4>  { typedef unsigned char type; };
    template <> struct DecodedDestinationFromIndex<5>  { typedef short type; };
    template <> struct DecodedDestinationFromIndex<6>  { typedef unsigned short type; };
    template <> struct DecodedDestinationFromIndex<7>  { typedef int type; };
    template <> struct DecodedDestinationFromIndex<8>  { typedef unsigned int type; };
    template <> struct DecodedDestinationFromIndex<9>  { typedef long type; };
    template <> struct DecodedDestinationFromIndex<10> { typedef unsigned long type; };
    template <> struct DecodedDestinationFromIndex<11> { typedef long long type; };
    template <> struct DecodedDestinationFromIndex<12> { typedef unsigned long long type; };
    template <> struct DecodedDestinationFromIndex<13> { typedef int128_t type; };
    template <> struct DecodedDestinationFromIndex<14> { typedef uint128_t type; };

    template <size_t N, typename W> inline bool decoded_fits_destination_indexed( W decoded_value )
    {
        return decoded_fits_destination_typed( decoded_value, DecodedDestination<typename DecodedDestinationFromIndex<N>::type>() );
    }

    /**
        Does a raw bit field survive the trip into the caller's destination type?
        A raw bit field carries a bit pattern, not a signed value, so the sign test above does not apply: the read is accepted when the low bits bits of the destination's two's complement value equal the bits read. ff ff ff ff in 32 bits reads into an int32_t as -1, c8 in 8 bits reads into a char of either signedness, and the 16 bit field ffc8 reads into a signed char as -56. A field the destination cannot hold, such as 300 in 16 bits into a uint8_t or the 16 bit field 00c8 into a signed char, is refused. This is a read rule only: writing a negative value through a raw bit field stays caller error (see value_fits_in_bits).
     */

    template <typename T, typename W> inline bool decoded_bits_fit_destination_typed( W decoded_value, int bits, DecodedDestination<T> )
    {
        const T candidate = converted<T>( decoded_value );
        const W field_mask = bits >= int( sizeof( W ) * 8 ) ? ~W( 0 ) : ( W( 1 ) << bits ) - 1;
        return ( converted<W>( candidate ) & field_mask ) == decoded_value;
    }

    template <size_t N, typename W> inline bool decoded_bits_fit_destination_indexed( W decoded_value, int bits )
    {
        return decoded_bits_fit_destination_typed( decoded_value, bits, DecodedDestination<typename DecodedDestinationFromIndex<N>::type>() );
    }

    /**
        Does a value fit in a raw bit field of this width?
        This is the write side range check for serialize_bits and write_bits, and it runs on the caller's value before the macro narrows it to the group width. An assertion placed after the narrowing sees a value already truncated to the field, so it cannot report the out of range input it exists to diagnose: writing a 40 bit value in 8 bits arrives at BitWriter::WriteBits as the low 8 bits, in range by construction.
        The value is widened rather than narrowed, so a negative signed input arrives as a very large unsigned one and fails: a raw bit field is unsigned, and a signed value belongs in serialize_int over a range that includes it.
        @param value The caller's value.
        @param bits The field width in [1,64].
        @returns True if the value fits in that many bits.
     */

    template <typename T> inline bool value_fits_in_bits( T value, int bits )
    {
        const uint64_t widened = uint64_t( value );
        return bits >= 64 || widened <= ( ( uint64_t(1) << bits ) - 1 );
    }

    /**
        Reverse the order of bytes in a 64 bit integer.
        @param value The input value.
        @returns The input value with the byte order reversed.
     */

    inline uint64_t bswap( uint64_t value )
    {
#ifdef __GNUC__
        return __builtin_bswap64( value );
#else // #ifdef __GNUC__
        value = ( value & 0x00000000FFFFFFFF ) << 32 | ( value & 0xFFFFFFFF00000000 ) >> 32;
        value = ( value & 0x0000FFFF0000FFFF ) << 16 | ( value & 0xFFFF0000FFFF0000 ) >> 16;
        value = ( value & 0x00FF00FF00FF00FF ) << 8  | ( value & 0xFF00FF00FF00FF00 ) >> 8;
        return value;
#endif // #ifdef __GNUC__
    }

    /**
        Reverse the order of bytes in a 32 bit integer.
        @param value The input value.
        @returns The input value with the byte order reversed.
     */

    inline uint32_t bswap( uint32_t value )
    {
#ifdef __GNUC__
        return __builtin_bswap32( value );
#else // #ifdef __GNUC__
        return ( value & 0x000000ff ) << 24 | ( value & 0x0000ff00 ) << 8 | ( value & 0x00ff0000 ) >> 8 | ( value & 0xff000000 ) >> 24;
#endif // #ifdef __GNUC__
    }

    /**
        Reverse the order of bytes in a 16 bit integer.
        @param value The input value.
        @returns The input value with the byte order reversed.
     */

    inline uint16_t bswap( uint16_t value )
    {
        return static_cast<uint16_t>( ( value & 0x00ff ) << 8 | ( value & 0xff00 ) >> 8 );
    }

    /**
        Template to convert an integer value from local byte order to network byte order.
        IMPORTANT: Because most machines are little endian, serialize defines network byte order to be little endian.
        @param value The input value in local byte order. Supported integer types: uint64_t, uint32_t, uint16_t.
        @returns The input value converted to network byte order. If this processor is little endian the output is the same as the input. If the processor is big endian, the output is the input byte swapped.
        @see serialize::bswap
     */

    template <typename T> T host_to_network( T value )
    {
#if SERIALIZE_BIG_ENDIAN
        return bswap( value );
#else // #if SERIALIZE_BIG_ENDIAN
        return value;
#endif // #if SERIALIZE_BIG_ENDIAN
    }

    /**
        Template to convert an integer value from network byte order to local byte order.
        IMPORTANT: Because most machines are little endian, serialize defines network byte order to be little endian.
        @param value The input value in network byte order. Supported integer types: uint64_t, uint32_t, uint16_t.
        @returns The input value converted to local byte order. If this processor is little endian the output is the same as the input. If the processor is big endian, the output is the input byte swapped.
        @see serialize::bswap
     */

    template <typename T> T network_to_host( T value )
    {
#if SERIALIZE_BIG_ENDIAN
        return bswap( value );
#else // #if SERIALIZE_BIG_ENDIAN
        return value;
#endif // #if SERIALIZE_BIG_ENDIAN
    }

    /**
        Convert a signed integer to an unsigned integer with zig-zag encoding.
        0,-1,+1,-2,+2... becomes 0,1,2,3,4 ...
        @param n The input value.
        @returns The input value converted from signed to unsigned with zig-zag encoding.
     */

    inline uint32_t signed_to_unsigned( int32_t n )
    {
        // shift in the unsigned domain: left shift of a negative signed value is undefined behavior pre C++20
        return ( uint32_t(n) << 1 ) ^ ( 0 - ( uint32_t(n) >> 31 ) );
    }

    /**
        Convert an unsigned integer to as signed integer with zig-zag encoding.
        0,1,2,3,4... becomes 0,-1,+1,-2,+2...
        @param n The input value.
        @returns The input value converted from unsigned to signed with zig-zag encoding.
     */

    inline int32_t unsigned_to_signed( uint32_t n )
    {
        return int32_t( ( n >> 1 ) ^ ( 0 - ( n & 1 ) ) );
    }

    /**
        Why a read was refused. The closed list STANDARD.md defines under "Refusal reasons": every implementation in the family names these identically, and every refused conformance vector states the one it expects.
        A read stream latches the FIRST refusal and keeps reporting it: every later read on the failed stream fails too, but the reason is the cause, not the echo.
        Every reason but one is the wire's. REFUSAL_REJECTED is the caller's: the bytes were well formed and the caller's own validation refused the value, through serialize_reject or a nested object's Serialize returning false. A refused read stream never reports REFUSAL_NONE.
        The latch (refused if and only if a reason is recorded, the reason never changes once set, no read succeeds after a refusal) is modelled in tla/ReadStreamLatch.tla.
        Members are only ever appended, so no existing value moves: REFUSAL_REJECTED arrived last, in 2.1.0.
        @see ReadStream::GetRefusal
        @see serialize::refusal_name
     */

    enum Refusal
    {
        REFUSAL_NONE = 0,                   ///< the stream has not refused anything
        REFUSAL_PAST_END,                   ///< past_end: the read needs more bits than the stream holds
        REFUSAL_VALUE_OUT_OF_RANGE,         ///< value_out_of_range: a decoded value outside its declared range or domain
        REFUSAL_NONZERO_PADDING,            ///< nonzero_padding: an align's padding, or the final byte's unused bits, are not zero
        REFUSAL_TRAILING_DATA,              ///< trailing_data: whole bytes remain after the end of the object
        REFUSAL_NON_FINITE_FLOAT,           ///< non_finite_float: a float or double that is NaN or an infinity
        REFUSAL_INVALID_UTF8,               ///< invalid_utf8: a string payload that is not well formed UTF-8
        REFUSAL_EMBEDDED_NUL,               ///< embedded_nul: a zero byte among a string's transmitted bytes
        REFUSAL_NON_CANONICAL,              ///< non_canonical: an encoding a conforming writer never produces for the value it carries
        REFUSAL_REJECTED,                   ///< rejected: the bytes were well formed, and the reader's caller refused the value they carry (serialize_reject, or a nested object's Serialize returning false)
        REFUSAL_NUM_REASONS
    };

    /**
        The family wide name of a refusal reason, exactly as STANDARD.md and the conformance corpus spell it.
        @param refusal The refusal reason.
        @returns The name, for example "past_end". "none" for REFUSAL_NONE.
     */

    inline const char * refusal_name( Refusal refusal )
    {
        switch ( int( refusal ) )      // an int, so a value outside the list reaches the default without a warning that the default is unreachable
        {
            case REFUSAL_NONE:                  return "none";
            case REFUSAL_PAST_END:              return "past_end";
            case REFUSAL_VALUE_OUT_OF_RANGE:    return "value_out_of_range";
            case REFUSAL_NONZERO_PADDING:       return "nonzero_padding";
            case REFUSAL_TRAILING_DATA:         return "trailing_data";
            case REFUSAL_NON_FINITE_FLOAT:      return "non_finite_float";
            case REFUSAL_INVALID_UTF8:          return "invalid_utf8";
            case REFUSAL_EMBEDDED_NUL:          return "embedded_nul";
            case REFUSAL_NON_CANONICAL:         return "non_canonical";
            case REFUSAL_REJECTED:              return "rejected";
            default:                           return "unknown";
        }
    }

    /**
        Is this caller type an unsigned 64 bit integer, whose values above INT64_MAX turn negative when converted to int64_t? unsigned long and unsigned long long are always distinct types, so both are named, whichever of them uint64_t is.
     */

    template <typename T> struct ValueIsUnsigned64 { enum { value = 0 }; };
    template <> struct ValueIsUnsigned64<unsigned long> { enum { value = 1 }; };
    template <> struct ValueIsUnsigned64<unsigned long long> { enum { value = 1 }; };

    /**
        Does a ranged bound, as the caller passed it, fit int64? IMPLEMENTING.md U16: an unsigned 64 bit bound above INT64_MAX converts to a negative int64, so a declaration like [2^64 - 1, 0] would silently become [-1, 0]. Judged before anything narrows it.
        @param bound The caller's min or max.
        @returns True unless the bound is an unsigned 64 bit value above INT64_MAX.
     */

    template <typename T> inline bool bound_fits_int64( T bound )
    {
        return !( ValueIsUnsigned64<T>::value && uint64_t( bound ) > uint64_t( 0x7FFFFFFFFFFFFFFFULL ) );
    }

    template <typename T, typename U> inline bool int64_bounds_fit( T min, U max )
    {
        return bound_fits_int64( min ) && bound_fits_int64( max );
    }

    /**
        Are a ranged int's bounds int32? IMPLEMENTING.md U5: serialize_int's bounds are int32, and a min or max outside int32 is caller error, debug asserted on write and refused on read, judged on the caller's original expression before anything narrows it. Narrowed first, a bound of 2^32 + 5 would arrive as a legal 5, and an unsigned 2^64 - 1 as a legal -1, and the field would silently become a different one.
        @param min The caller's min, as passed.
        @param max The caller's max, as passed.
        @returns True if both bounds lie in [INT32_MIN, INT32_MAX].
     */

    template <typename T, typename U> inline bool int_bounds_are_int32( T min, U max )
    {
        if ( !int64_bounds_fit( min, max ) )
        {
            return false;
        }
        const int64_t lo = int64_t( -2147483647 ) - 1;
        const int64_t hi = int64_t( 2147483647 );
        return int64_t( min ) >= lo && int64_t( min ) <= hi && int64_t( max ) >= lo && int64_t( max ) <= hi;
    }

    /**
        Is the caller's value inside [min, max], judged on the value as the caller passed it? IMPLEMENTING.md, "The check model": a write side assertion inspects the caller's value before any narrowing. Converted to int64_t first, an unsigned 64 bit 2^64 - 1 becomes -1, which lies in [-1, 0], so a plain int64_t( value ) comparison passes a value the field cannot carry. An unsigned 64 bit value above INT64_MAX is outside every int64 range.
     */

    template <typename T> inline bool value_in_int64_range( T value, int64_t min, int64_t max )
    {
        if ( ValueIsUnsigned64<T>::value && uint64_t( value ) > uint64_t( 0x7FFFFFFFFFFFFFFFULL ) )
        {
            return false;
        }
        return int64_t( value ) >= min && int64_t( value ) <= max;
    }

    /**
        A ranged int's bounds, each evaluated once.
        serialize_int, serialize_int64 and their read_ and write_ forms bind the caller's min and max here, so a bound is evaluated exactly once whatever the build mode, and the fit check still judges the bound as the caller passed it, before anything narrows it.
     */

    struct IntBounds
    {
        int64_t low;                ///< the caller's min; not named min, which the macros' own parameter would replace
        int64_t high;               ///< the caller's max
        bool fits;                  ///< int_bounds_are_int32 or int64_bounds_fit, judged on the caller's original bounds
    };

    template <typename T, typename U> inline IntBounds int32_bounds( T min, U max )
    {
        IntBounds bounds;
        bounds.fits = int_bounds_are_int32( min, max );
        bounds.low = converted<int64_t>( min );
        bounds.high = converted<int64_t>( max );
        return bounds;
    }

    template <typename T, typename U> inline IntBounds int64_bounds( T min, U max )
    {
        IntBounds bounds;
        bounds.fits = int64_bounds_fit( min, max );
        bounds.low = converted<int64_t>( min );
        bounds.high = converted<int64_t>( max );
        return bounds;
    }

    /**
        A raw bit field's width, evaluated once. The caller's bits when it lies in [1,64], judged before any narrowing, and 0 otherwise. 0 is never a legal width, so the macros refuse it on read and assert on it on write.
     */

    template <typename T> inline int bit_count( T bits )
    {
        if ( bits > 0 && bits <= 64 )
        {
            return converted<int>( bits );
        }
        return 0;
    }

    /**
        The caller's value, evaluated once, with the write side range assertion made on it before the macro narrows it.
     */

    template <typename T> inline T asserted_in_int64_range( T value, int64_t min, int64_t max )
    {
        serialize_assert( value_in_int64_range( value, min, max ) );
        (void) min;
        (void) max;
        return value;
    }

    template <typename T> inline T asserted_fits_in_bits( T value, int bits )
    {
        serialize_assert( value_fits_in_bits( value, bits ) );
        (void) bits;
        return value;
    }

    /**
        The 128 bit companion of value_in_int64_range: an unsigned 128 bit value with its top bit set is outside every int128 range, though it converts to a negative int128.
     */

    template <typename T> inline bool value_in_int128_range( T value, int128_t min, int128_t max )
    {
        return int128_t( value ) >= min && int128_t( value ) <= max;
    }

    inline bool value_in_int128_range( uint128_t value, int128_t min, int128_t max )
    {
        if ( ( value >> 127 ) != uint128_t( 0 ) )
        {
            return false;
        }
        return int128_t( value ) >= min && int128_t( value ) <= max;
    }

    /**
        Does a 128 bit ranged bound, as the caller passed it, fit int128? An unsigned 128 bit bound with its top bit set converts to a negative int128 (U16). Every narrower type fits.
     */

    template <typename T> inline bool bound_fits_int128( T )
    {
        return true;
    }

    inline bool bound_fits_int128( uint128_t bound )
    {
        return ( bound >> 127 ) == uint128_t( 0 );
    }

    template <typename T, typename U> inline bool int128_bounds_fit( T min, U max )
    {
        return bound_fits_int128( min ) && bound_fits_int128( max );
    }

    /**
        Is this float finite? Exactly the float32 bit pattern test: the exponent field is all ones for NaN (any payload, either sign) and for both infinities, and for nothing else. Every other pattern, -0 and the subnormals included, is finite.
        Tested on the bits rather than with isfinite or x - x == 0, so no floating point environment, contraction setting or fast math flag can change the answer.
     */

    inline bool float_bits_are_finite( uint32_t bits )
    {
        return ( bits & 0x7F800000u ) != 0x7F800000u;
    }

    /**
        Is this double finite? The float64 twin of float_bits_are_finite: the exponent field is all ones for NaN and the infinities, and for nothing else.
     */

    inline bool double_bits_are_finite( uint64_t bits )
    {
        return ( bits & 0x7FF0000000000000ULL ) != 0x7FF0000000000000ULL;
    }

#if !SERIALIZE_NO_FLOAT
    /**
        Is this float finite? The bit test behind float_bits_are_finite, by value, for the compressed float declaration checks.
     */

    inline bool float_is_finite( float value )
    {
        uint32_t bits;
        memcpy( &bits, &value, sizeof( bits ) );
        return float_bits_are_finite( bits );
    }
#endif // !SERIALIZE_NO_FLOAT

    /**
        Bitpacks unsigned integer values to a buffer.
        Integer bit values are written to a 64 bit scratch value from right to left.
        Once the scratch fills to 64 bits it is flushed to memory as a qword; the handful of bits that spilled past 64 carry over into the next scratch. Flushing half as often as a dword design makes writes ~30% faster.
        The bit stream is written to memory in little endian order, which is considered network byte order for this library.
        IMPORTANT: The buffer size must be a multiple of 8 bytes, because words are stored to memory 8 bytes at a time. Bytes past the end of the written data are only ever written as zeros.
        IMPORTANT: The buffer must not overlap the BitWriter object itself. The hot write methods promise this to the compiler with a restrict qualified this pointer (see WriteBits), and it is asserted in debug builds.
        @see BitReader
     */

    class BitWriter
    {
    public:

        BitWriter() : m_data( NULL ), m_scratch( 0 ), m_numBits( 0 ), m_bitsWritten( 0 ), m_wordIndex( 0 ), m_scratchBits( 0 ) {}

        void Initialize( void * serialize_restrict data, int64_t bytes )
        {
            serialize_assert( data );
            serialize_assert( ( bytes % 8 ) == 0 );
            serialize_assert( static_cast<const uint8_t*>( data ) + bytes <= static_cast<const uint8_t*>( static_cast<const void*>( this ) ) || static_cast<const uint8_t*>( static_cast<const void*>( this + 1 ) ) <= static_cast<const uint8_t*>( data ) );   // the buffer must not overlap the writer object itself: WriteBits and friends promise this to the compiler (see WriteBits)
            m_data = static_cast<uint8_t*>( data );
            m_numBits = bytes * 8;
            m_bitsWritten = 0;
            m_wordIndex = 0;
            m_scratch = 0;
            m_scratchBits = 0;
        }

        /**
            Bit writer constructor.
            Creates a bit writer object to write to the specified buffer.
            @param data The pointer to the buffer to fill with bitpacked data. Does not need to be aligned: each word is stored with memcpy, matching the bit reader. Must not overlap the BitWriter object itself (see WriteBits).
            @param bytes The size of the buffer in bytes. Must be a multiple of 8, because the bit writer stores qwords to memory. Buffer sizes are effectively unlimited, because bit counts are stored in 64 bit signed integers.
         */

        BitWriter( void * serialize_restrict data, int64_t bytes ) : m_data( static_cast<uint8_t*>( data ) )
        {
            serialize_assert( data );
            serialize_assert( ( bytes % 8 ) == 0 );
            serialize_assert( static_cast<const uint8_t*>( data ) + bytes <= static_cast<const uint8_t*>( static_cast<const void*>( this ) ) || static_cast<const uint8_t*>( static_cast<const void*>( this + 1 ) ) <= static_cast<const uint8_t*>( data ) );   // the buffer must not overlap the writer object itself: WriteBits and friends promise this to the compiler (see WriteBits)
            m_numBits = bytes * 8;
            m_bitsWritten = 0;
            m_wordIndex = 0;
            m_scratch = 0;
            m_scratchBits = 0;
        }

        /**
            Write bits to the buffer.
            Bits are written to the buffer as-is, without padding to nearest byte. Will assert if you try to write past the end of the buffer.
            A boolean value writes just 1 bit to the buffer, a value in range [0,31] can be written with just 5 bits and so on.
            IMPORTANT: When you have finished writing to your buffer, take care to call BitWrite::FlushBits, otherwise the last word of data will not get flushed to memory!
            @param value The integer value to write to the buffer. Must be in [0,(1<<bits)-1].
            @param bits The number of bits to encode in [1,32].
            @see BitReader::ReadBits
         */

        // serialize_restrict on 'this': m_data is a uint8_t pointer, and a uint8_t store legally aliases
        // anything -- including this object's own members. Without the qualifier, in any serialize function
        // it does not fully inline, the compiler is forced to reload m_scratch / m_scratchBits / m_wordIndex /
        // m_bitsWritten from memory after every word flushed to the buffer, because the flush store could have
        // modified them. Restricting 'this' promises the buffer never overlaps the writer object itself
        // (asserted in the constructor in debug builds), which lets member state stay in registers across
        // consecutive writes. Measured on Apple Silicon (Apple clang 21, -O3): +38% stream write throughput,
        // +38% to +152% on schema-generated write paths, zero change where serialize functions
        // fully inline (the raw bitpacker loop compiles to identical code). The read path does not need this:
        // the branchless reader stores nothing through m_data, so it already keeps its state in registers.

        SERIALIZE_ALWAYS_INLINE void WriteBits( uint32_t value, int bits ) serialize_restrict
        {
            serialize_assert( m_data );                 // if this fires, the writer was used before Initialize
            serialize_assert( bits > 0 );
            serialize_assert( bits <= 32 );
            serialize_assert( m_bitsWritten + bits <= m_numBits );
            serialize_assert( uint64_t( value ) <= ( ( 1ULL << bits ) - 1 ) );
            serialize_assert( m_scratchBits == m_bitsWritten % 64 );    // writing after FlushBits mid-stream is not supported (see WriteBytes)

            m_scratch |= uint64_t( value ) << m_scratchBits;

            const int newScratchBits = m_scratchBits + bits;

            if ( newScratchBits >= 64 )
            {
                const uint64_t word = host_to_network( m_scratch );
                memcpy( m_data + static_cast<size_t>( m_wordIndex ) * 8, &word, sizeof( word ) );
                m_wordIndex++;
                // recover the bits that spilled past 64. newScratchBits >= 64 with bits <= 32 implies the shift is in [1,32]
                m_scratch = uint64_t( value ) >> ( 64 - m_scratchBits );
                m_scratchBits = newScratchBits - 64;
            }
            else
            {
                m_scratchBits = newScratchBits;
            }

            m_bitsWritten += bits;
        }

        /**
            Write an alignment to the bit stream, padding zeros so the bit index becomes is a multiple of 8.
            This is useful if you want to write some data to a packet that should be byte aligned. For example, an array of bytes, or a string.
            IMPORTANT: If the current bit index is already a multiple of 8, nothing is written.
            @see BitReader::ReadAlign
         */

        SERIALIZE_ALWAYS_INLINE void WriteAlign()
        {
            const int remainderBits = static_cast<int>( m_bitsWritten % 8 );

            if ( remainderBits != 0 )
            {
                uint32_t zero = 0;
                WriteBits( zero, 8 - remainderBits );
                serialize_assert( ( m_bitsWritten % 8 ) == 0 );
            }
        }

        /**
            Write an array of bytes to the bit stream.
            Use this when you have to copy a large block of data into your bitstream.
            Faster than just writing each byte to the bit stream via BitWriter::WriteBits( value, 8 ), because it aligns to byte index and copies into the buffer without bitpacking.
            The body is fused: one qword store flushes the partial scratch word (its high bytes are zero and the payload overwrites them), one bulk copy lands the whole payload at the byte cursor, and one qword load reloads the trailing partial word into the scratch — masked to its tail bits — so later writes pack into it exactly as if its bytes had gone through the packer.
            The old shape pushed the block's head and tail through the packer a byte at a time, and that loop priced the function out of inlining in generated callers (refused at cost 345 against threshold 225 for a string body; fused it inlines at cost 90); serialize.c fused its body first, and the wire bytes are identical either way.
            The tail load reads only the word the final flush is already obliged to store, and the byte-swapped scratch is what makes the edge words single moves on either endianness — the golden vectors pin that, and CI runs them on s390x.
            @param data The byte array data to write to the bit stream.
            @param bytes The number of bytes to write.
            @see BitReader::ReadBytes
         */

        void WriteBytes( const uint8_t * serialize_restrict data, int64_t bytes ) serialize_restrict     // restrict qualified this: see WriteBits
        {
            serialize_assert( m_data );                 // if this fires, the writer was used before Initialize
            serialize_assert( data || bytes == 0 );
            serialize_assert( uint64_t(m_bitsWritten) + uint64_t(bytes) * 8 <= uint64_t(m_numBits) );
            serialize_assert( ( m_bitsWritten % 8 ) == 0 );                         // byte aligned (GetAlignBits() == 0, spelled directly: a restrict qualified function cannot call unqualified members on some compilers)
            serialize_assert( m_scratchBits == m_bitsWritten % 64 );                // mid-stream the scratch tracks the cursor (writing after FlushBits mid-stream was never supported)

            // the head: one word store, not a byte loop. the partial scratch word goes to the
            // buffer whole — its low scratchBits are the bytes already written, its high bytes
            // are zero, and the payload copy below overwrites exactly those zero bytes. the
            // buffer size is a multiple of 8, so the qword store stays in bounds (see FlushBits).
            if ( m_scratchBits != 0 )
            {
                const uint64_t word = host_to_network( m_scratch );
                SERIALIZE_BULK_COPY( m_data + static_cast<size_t>( m_wordIndex ) * 8, &word, sizeof( word ) );
            }

            // the body: the whole payload, straight in at the byte cursor
            if ( bytes > 0 )
            {
                SERIALIZE_BULK_COPY( m_data + static_cast<size_t>( m_bitsWritten >> 3 ), data, static_cast<size_t>( bytes ) );
            }

            m_bitsWritten += bytes * 8;
            m_wordIndex = m_bitsWritten / 64;

            // the tail: reload the trailing partial word into the scratch, masked to its tail
            // bits, so later writes pack into it exactly as if its bytes had gone through the
            // packer. the load reads the word the final flush is already obliged to store
            // (tailBits != 0 keeps m_scratchBits != 0, so FlushBits WILL store it), so it
            // touches no memory the stream does not already own; the bits above the tail are
            // whatever the buffer held, and the mask discards them.
            const int tailBits = static_cast<int>( m_bitsWritten % 64 );
            if ( tailBits != 0 )
            {
                uint64_t word;
                SERIALIZE_BULK_COPY( &word, m_data + static_cast<size_t>( m_wordIndex ) * 8, sizeof( word ) );
                m_scratch = network_to_host( word ) & ( ( uint64_t(1) << tailBits ) - 1 );
            }
            else
            {
                m_scratch = 0;
            }
            m_scratchBits = tailBits;
        }

        /**
            Flush any remaining bits to memory.
            Call this once after you've finished writing bits to flush the last word of scratch to memory!
            @see BitWriter::WriteBits
         */

        void FlushBits() serialize_restrict     // restrict qualified this: see WriteBits
        {
            if ( m_scratchBits != 0 )
            {
                serialize_assert( m_data );             // if this fires, the writer was used before Initialize
                serialize_assert( m_scratchBits < 64 );
                const uint64_t word = host_to_network( m_scratch );
                memcpy( m_data + static_cast<size_t>( m_wordIndex ) * 8, &word, sizeof( word ) );     // stores a full qword: the buffer size is a multiple of 8 so this stays in bounds, and bytes past the written data are zeros
                m_scratch = 0;
                m_scratchBits = 0;
                m_wordIndex++;
            }
        }

        /**
            How many align bits would be written, if we were to write an align right now?
            @returns Result in [0,7], where 0 is zero bits required to align (already aligned) and 7 is worst case.
         */

        int GetAlignBits() const
        {
            return static_cast<int>( ( 8 - ( m_bitsWritten % 8 ) ) % 8 );
        }

        /**
            How many bits have we written so far?
            @returns The number of bits written to the bit buffer.
         */

        int64_t GetBitsWritten() const
        {
            return m_bitsWritten;
        }

        /**
            How many bits are still available to write?
            For example, if the buffer size is 8, we have 64 bits available to write; if we have already written 10 bits then 54 are still available to write.
            @returns The number of bits available to write.
         */

        int64_t GetBitsAvailable() const
        {
            return m_numBits - m_bitsWritten;
        }

        /**
            Get a pointer to the data written by the bit writer.
            Corresponds to the data block passed in to the constructor.
            @returns Pointer to the data written by the bit writer.
         */

        const uint8_t * GetData() const
        {
            return m_data;
        }

        /**
            The number of bytes flushed to memory.
            This is effectively the size of the packet that you should send after you have finished bitpacking values with this class.
            The returned value is not always a multiple of 8, even though we flush qwords to memory. You won't miss any data in this case because the order of bits written is designed to work with the little endian memory layout.
            IMPORTANT: Make sure you call BitWriter::FlushBits before calling this method, otherwise you risk missing the last word of data.
         */

        int64_t GetBytesWritten() const
        {
            return ( m_bitsWritten + 7 ) / 8;
        }

    private:

        uint8_t * m_data;               ///< The buffer we are writing to. The buffer size is a multiple of 8, so qword stores always stay in bounds.
        uint64_t m_scratch;             ///< The scratch value where we write bits to (right to left). When it fills to 64 bits it is stored to memory as a qword and the bits that spilled past 64 carry over.
        int64_t m_numBits;              ///< The number of bits in the buffer. This is equivalent to the size of the buffer in bytes multiplied by 8.
        int64_t m_bitsWritten;          ///< The number of bits written so far.
        int64_t m_wordIndex;            ///< The current word index. The next word flushed to memory will be at this index in m_data.
        int m_scratchBits;              ///< The number of valid bits in scratch, in [0,63].
    };

    /**
        Does this byte count fit a signed bit cursor?
        The cursor stores the size in bits, eight per byte. Poison steps one past
        that, and rounding the cursor up to a byte adds 7. A negative count, or
        one whose bit count does not leave those 8 bits, is not a size: the
        multiply is not performed, and the reader stays empty.
        The largest accepted count is the greatest multiple of 8 that is at most
        INT64_MAX - 8, divided by 8. One above that still fits in a signed
        multiply and still does not leave the 8 bits.
     */

    inline bool byte_count_fits_reader( int64_t bytes )
    {
        const int64_t max_bytes = ( INT64_MAX - 15 ) / 8;
        // one unsigned compare: a negative count converts above every accepted count
        return uint64_t( bytes ) <= uint64_t( max_bytes );
    }

    serialize_static_assert( ( ( INT64_MAX - 15 ) / 8 ) * 8 <= INT64_MAX - 8, "the largest read count leaves cursor headroom" );
    serialize_static_assert( ( ( ( INT64_MAX - 15 ) / 8 ) + 1 ) * 8 > INT64_MAX - 8, "one more byte does not leave cursor headroom" );

    /**
        Reads bit packed integer values from a buffer.
        Relies on the user reconstructing the exact same set of bit reads as bit writes when the buffer was written. This is an unattributed bitpacked binary stream!
        Implementation: branchless. Each read loads a 64 bit window from the current byte position with memcpy and shifts by the bit remainder.
        There is no scratch state and no refill branch, so reads carry no dependency between calls other than advancing the bit index. This makes the reader significantly faster than a word-at-a-time design.
        IMPORTANT: The buffer allocation must extend at least 8 bytes past the end of the packet data, because the reader loads 8 byte windows at byte granularity. The bytes past the end are loaded but never interpreted.
     */

    class BitReader
    {
    public:

        BitReader()
        {
            m_data = NULL;
            m_numBytes = 0;
            m_numBits = 0;
            m_bitsRead = 0;
        }

        void Initialize( const void * serialize_restrict data, int64_t bytes )
        {
            serialize_assert( data );
            m_data = static_cast<const uint8_t*>( data );
            // the count is judged before the multiply. a rejected count is an empty reader
            if ( !byte_count_fits_reader( bytes ) )
            {
                m_numBytes = 0;
                m_numBits = 0;
                m_bitsRead = 0;
                return;
            }
            m_numBytes = bytes;
            m_numBits = m_numBytes * 8;
            m_bitsRead = 0;
        }

        /**
            Bit reader constructor.
            Any buffer size is supported, as packets read from the network need not be a multiple of any word size.
            IMPORTANT: The actual buffer allocated for the packet data must extend at least 8 bytes past the end of the data, because the reader loads a 64 bit window from the current byte position, and near the end of the stream that window begins inside the final bytes. The bytes past the end are loaded but never interpreted.
            @param data Pointer to the bitpacked data to read. Does not need to be aligned: the reader loads each window with memcpy, which packet payloads require because they typically start at an unaligned offset once the transport header is stripped.
            @param bytes The number of bytes of bitpacked data to read. A count byte_count_fits_reader rejects leaves the reader empty; the bit count is not formed.
            @see BitWriter
         */

        BitReader( const void * serialize_restrict data, int64_t bytes ) : m_data( static_cast<const uint8_t*>( data ) ), m_numBits( byte_count_fits_reader( bytes ) ? bytes * 8 : 0 ), m_numBytes( byte_count_fits_reader( bytes ) ? bytes : 0 ), m_bitsRead( 0 )
        {
            serialize_assert( data );
        }

        /**
            Would the bit reader would read past the end of the buffer if it read this many bits?
            A reader whose position has been poisoned (see BitReader::PoisonPosition) answers true for every bit count, zero included, which is what makes the failure latch total.
            @param bits The number of bits that would be read.
            @returns True if reading the number of bits would read past the end of the buffer.
         */

        bool WouldReadPastEnd( int bits ) const
        {
            // subtract, do not add. both ends are in range: the byte count was
            // checked, and the cursor is inside the buffer or one past it (poison)
            return int64_t( bits ) > m_numBits - m_bitsRead;
        }

        /**
            Latch the reader into the failed state.
            Failure is terminal: nothing after a failing read has a defined position, so nothing after it is interpretable. The position is poisoned one bit past the end of the buffer, so the past-end check every read already performs refuses every later read and the latch costs the read path nothing. Cleared only by Initialize, which points the reader at a new buffer.
            @see BitReader::WouldReadPastEnd
         */

        SERIALIZE_ALWAYS_INLINE void PoisonPosition()
        {
            m_bitsRead = m_numBits + 1; // fits: byte_count_fits_reader left a bit above the cursor
        }

        /**
            Read bits from the bit buffer.
            This function will assert in debug builds if this read would read past the end of the buffer.
            In production situations, the higher level ReadStream takes care of checking all packet data and never calling this function if it would read past the end of the buffer.
            @param bits The number of bits to read in [1,32].
            @returns The integer value read in range [0,(1<<bits)-1].
            @see BitReader::WouldReadPastEnd
            @see BitWriter::WriteBits
         */

        SERIALIZE_ALWAYS_INLINE uint32_t ReadBits( int bits )
        {
            serialize_assert( m_data );                 // if this fires, the reader was used before Initialize
            serialize_assert( bits > 0 );
            serialize_assert( bits <= 32 );
            serialize_assert( int64_t( bits ) <= m_numBits - m_bitsRead );

            // loads up to 7 bytes past the last data byte: the allocation contract covers this
            uint64_t window;
            memcpy( &window, m_data + ( m_bitsRead >> 3 ), sizeof( window ) );
            window = network_to_host( window );

            const uint32_t output = uint32_t( window >> ( m_bitsRead & 7 ) ) & uint32_t( ( uint64_t(1) << bits ) - 1 );

            m_bitsRead += bits;

            return output;
        }

        /**
            Read an align.
            Call this on read to correspond to a WriteAlign call when the bitpacked buffer was written.
            This makes sure we skip ahead to the next aligned byte index. As a safety check, we verify that the padding to next byte is zero bits and return false if that's not the case.
            This will typically abort packet read. Just another safety measure...
            @returns True if we successfully read an align and skipped ahead past zero pad, false otherwise (probably means, no align was written to the stream).
            @see BitWriter::WriteAlign
         */

        SERIALIZE_ALWAYS_INLINE bool ReadAlign()
        {
            const int remainderBits = static_cast<int>( m_bitsRead % 8 );
            if ( remainderBits != 0 )
            {
                uint32_t value = ReadBits( 8 - remainderBits );
                serialize_assert( m_bitsRead % 8 == 0 );
                if ( value != 0 )
                    return false;
            }
            return true;
        }

        /**
            Read bytes from the bitpacked data.
            @see BitWriter::WriteBytes
         */

        void ReadBytes( uint8_t * serialize_restrict data, int64_t bytes )
        {
            serialize_assert( m_data );                 // if this fires, the reader was used before Initialize
            serialize_assert( data || bytes == 0 );
            serialize_assert( GetAlignBits() == 0 );
            serialize_assert( bytes >= 0 );
            serialize_assert( m_bitsRead <= m_numBits );
            serialize_assert( bytes <= ( m_numBits - m_bitsRead ) / 8 );

            // the bit index is byte aligned here (see the align assert), so this is a straight copy —
            // through SERIALIZE_BULK_COPY, because a plain memcpy spelling here re-arms the fortify
            // capture the word moves already dodge
            if ( bytes > 0 )
            {
                SERIALIZE_BULK_COPY( data, m_data + ( m_bitsRead >> 3 ), static_cast<size_t>( bytes ) );
            }

            m_bitsRead += bytes * 8;
        }

        /**
            How many align bits would be read, if we were to read an align right now?
            @returns Result in [0,7], where 0 is zero bits required to align (already aligned) and 7 is worst case.
         */

        int GetAlignBits() const
        {
            return static_cast<int>( ( 8 - m_bitsRead % 8 ) % 8 );
        }

        /**
            How many bits have we read so far?
            @returns The number of bits read from the bit buffer so far.
         */

        int64_t GetBitsRead() const
        {
            return m_bitsRead;
        }

        /**
            How many bits are still available to read?
            For example, if the buffer size is 8, we have 64 bits available to read; if we have already read 10 bits then 54 are still available to read.
            @returns The number of bits available to read.
         */

        int64_t GetBitsRemaining() const
        {
            return m_numBits - m_bitsRead;
        }

    private:

        const uint8_t * serialize_restrict m_data;          ///< The bitpacked data we're reading. The allocation extends at least 8 bytes past the end of the data.
        int64_t m_numBits;                                  ///< Number of bits to read in the buffer. Of course, we can't *really* know this so it's actually m_numBytes * 8.
        int64_t m_numBytes;                                 ///< Number of bytes to read in the buffer. We know this, and this is the non-rounded up version.
        int64_t m_bitsRead;                                 ///< Number of bits read from the buffer so far. This is the only state the reader carries between reads.
    };

    /**
        Functionality common to all stream classes.
     */

    class BaseStream
    {
    public:

        /**
            Base stream constructor.
         */

        explicit BaseStream() : m_context( NULL ), m_allocator( NULL ) {}

        /**
            Set a context on the stream.
            The context lets you pass data through to your serialize functions, for example lookup tables or min/max ranges needed to read and write values.
            Call BaseStream::GetContext inside your serialize method to retrieve it.
         */

        void SetContext( void * context )
        {
            m_context = context;
        }

        /**
            Get the context pointer set on the stream.

            @returns The context pointer. May be NULL.
         */

        void * GetContext() const
        {
            return m_context;
        }

        /**
            Set an allocator pointer on the stream.
            This can be helpful if you want to perform allocations within serialize functions.
         */

        void SetAllocator( void * allocator )
        {
            m_allocator = allocator;
        }

        /**
            Get the allocator pointer set on the stream.

            @returns The allocator pointer. May be NULL.
         */

        void * GetAllocator() const
        {
            return m_allocator;
        }

    private:

        void * m_context;                           ///< The context pointer set on the stream. May be NULL.
        void * m_allocator;                         ///< The allocator pointer set on the stream. May be NULL.
    };

    /**
        Stream class for writing bitpacked data.
        This class is a wrapper around the bit writer class. Its purpose is to provide unified interface for reading and writing.
        You can determine if you are writing to a stream by calling Stream::IsWriting inside your templated serialize method.
        This is evaluated at compile time, letting the compiler generate optimized serialize functions without the hassle of maintaining separate read and write functions.
        IMPORTANT: Generally, you don't call methods on this class directly. Use the serialize_* macros instead.
        @see BitWriter
     */

    class WriteStream : public BaseStream
    {
    public:

        enum { IsWriting = 1 };
        enum { IsReading = 0 };

        WriteStream() : m_writer() {}

        void Initialize( uint8_t * buffer, int64_t bytes )
        {
            m_writer.Initialize( buffer, bytes );
        }

        /**
            Write stream constructor.
            @param buffer The buffer to write to. Does not need to be aligned.
            @param bytes The number of bytes in the buffer. Must be a multiple of 8, because the bit writer stores qwords to memory.
         */

        WriteStream( uint8_t * buffer, int64_t bytes ) : m_writer( buffer, bytes ) {}

        /**
            Serialize an integer (write).
            @param value The integer value in [min,max].
            @param min The minimum value.
            @param max The maximum value.
            @returns Always returns true. All checking is performed by debug asserts only on write.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeInteger( int32_t value, int32_t min, int32_t max )
        {
            serialize_assert( min <= max );
            serialize_assert( value >= min );
            serialize_assert( value <= max );
            const int bits = bits_required( static_cast<uint32_t>( min ), static_cast<uint32_t>( max ) );
            if ( bits == 0 )
            {
                return true;                // degenerate range: the value IS the range, nothing to send
            }
            // subtract in the unsigned domain: value - min overflows signed arithmetic when the range is wider than 2^31
            uint32_t unsigned_value = uint32_t(value) - uint32_t(min);
            m_writer.WriteBits( unsigned_value, bits );
            return true;
        }

        /**
            Serialize a 64 bit integer (write).
            @param value The integer value in [min,max].
            @param min The minimum value.
            @param max The maximum value.
            @returns Always returns true. All checking is performed by debug asserts only on write.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeInteger64( int64_t value, int64_t min, int64_t max )
        {
            serialize_assert( min <= max );
            serialize_assert( value >= min );
            serialize_assert( value <= max );
            const int bits = bits_required64( uint64_t(min), uint64_t(max) );
            if ( bits == 0 )
            {
                return true;                // degenerate range: the value IS the range, nothing to send
            }
            // subtract in the unsigned domain: value - min overflows signed arithmetic when the range is wider than 2^63
            const uint64_t unsigned_value = uint64_t(value) - uint64_t(min);
            if ( bits <= 32 )
            {
                m_writer.WriteBits( uint32_t( unsigned_value ), bits );
            }
            else
            {
                // low dword first, then the high remainder: same convention as serialize_bits and serialize_uint64
                m_writer.WriteBits( uint32_t( unsigned_value & 0xFFFFFFFF ), 32 );
                m_writer.WriteBits( uint32_t( unsigned_value >> 32 ), bits - 32 );
            }
            return true;
        }

        /**
            Serialize a 128 bit integer (write).
            @param value The integer value in [min,max].
            @param min The minimum value.
            @param max The maximum value.
            @returns Always returns true. All checking is performed by debug asserts only on write.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeInteger128( int128_t value, int128_t min, int128_t max )
        {
            serialize_assert( min <= max );
            serialize_assert( value >= min );
            serialize_assert( value <= max );
            const int bits = bits_required128( uint128_t(min), uint128_t(max) );
            if ( bits == 0 )
            {
                return true;                // degenerate range: the value IS the range, nothing to send
            }
            // subtract in the unsigned domain: value - min overflows signed arithmetic when the range is wider than 2^127
            const uint128_t unsigned_value = uint128_t(value) - uint128_t(min);
            // 32 bit groups, least significant first: the same convention as serialize_bits, serialize_uint64 and the wide fixed point path
            const uint32_t group0 = uint32_t( uint64_t( unsigned_value       ) & 0xFFFFFFFF );
            const uint32_t group1 = uint32_t( uint64_t( unsigned_value >> 32 ) & 0xFFFFFFFF );
            const uint32_t group2 = uint32_t( uint64_t( unsigned_value >> 64 ) & 0xFFFFFFFF );
            const uint32_t group3 = uint32_t( uint64_t( unsigned_value >> 96 ) & 0xFFFFFFFF );
            if ( bits <= 32 )
            {
                m_writer.WriteBits( group0, bits );
            }
            else if ( bits <= 64 )
            {
                m_writer.WriteBits( group0, 32 );
                m_writer.WriteBits( group1, bits - 32 );
            }
            else if ( bits <= 96 )
            {
                m_writer.WriteBits( group0, 32 );
                m_writer.WriteBits( group1, 32 );
                m_writer.WriteBits( group2, bits - 64 );
            }
            else
            {
                m_writer.WriteBits( group0, 32 );
                m_writer.WriteBits( group1, 32 );
                m_writer.WriteBits( group2, 32 );
                m_writer.WriteBits( group3, bits - 96 );
            }
            return true;
        }

        /**
            Serialize a number of bits (write).
            @param value The unsigned integer value to serialize. Must be in range [0,(1<<bits)-1].
            @param bits The number of bits to write in [1,32].
            @returns Always returns true. All checking is performed by debug asserts on write.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeBits( uint32_t value, int bits )
        {
            serialize_assert( bits > 0 );
            serialize_assert( bits <= 32 );
            m_writer.WriteBits( value, bits );
            return true;
        }

        /**
            Serialize an array of bytes (write).
            @param data Array of bytes to be written.
            @param bytes The number of bytes to write.
            @returns Always returns true. All checking is performed by debug asserts on write.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeBytes( const uint8_t * data, int64_t bytes )
        {
            serialize_assert( data || bytes == 0 );
            serialize_assert( bytes >= 0 );
            // IMPLEMENTING.md U10: room for the align and the payload together, before the align writes
            serialize_assert( uint64_t( GetAlignBits() ) + uint64_t( bytes ) * 8 <= uint64_t( m_writer.GetBitsAvailable() ) );
            SerializeAlign();
            m_writer.WriteBytes( data, bytes );
            return true;
        }

        /**
            Serialize an align (write).
            @returns Always returns true. All checking is performed by debug asserts on write.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeAlign()
        {
            m_writer.WriteAlign();
            return true;
        }

        /**
            Serialize the end of the object (write).
            Writes nothing. The writer already leaves the unused bits of the final byte zero, and the end of the object is wherever its last field left the bit index, so the stream a writer reports with GetBytesProcessed ends exactly where a reader's end expects it.
            @returns Always returns true.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeEnd()
        {
            return true;
        }

        /**
            If we were to write an align right now, how many bits would be required?
            @returns The number of zero pad bits required to achieve byte alignment in [0,7].
         */

        int GetAlignBits() const
        {
            return m_writer.GetAlignBits();
        }

        /**
            Flush the stream to memory after you finish writing.
            Always call this after you finish writing and before you call WriteStream::GetData, or you'll potentially truncate the last word of data you wrote.
            @see BitWriter::FlushBits
         */

        void Flush()
        {
            m_writer.FlushBits();
        }

        /**
            Get a pointer to the data written by the stream.
            IMPORTANT: Call WriteStream::Flush before you call this function!
            @returns A pointer to the data written by the stream
         */

        const uint8_t * GetData() const
        {
            return m_writer.GetData();
        }

        /**
            How many bytes have been written so far?
            @returns Number of bytes written. This is effectively the packet size.
         */

        int64_t GetBytesProcessed() const
        {
            return m_writer.GetBytesWritten();
        }

        /**
            Get number of bits written so far.
            @returns Number of bits written.
         */

        int64_t GetBitsProcessed() const
        {
            return m_writer.GetBitsWritten();
        }

        /**
            How many bits of room are left in the buffer?
            @returns The number of bits that can still be written.
         */

        int64_t GetBitsAvailable() const
        {
            return m_writer.GetBitsAvailable();
        }

    private:

        BitWriter m_writer;                 ///< The bit writer used for all bitpacked write operations.
    };

    /**
        Stream class for reading bitpacked data.
        This class is a wrapper around the bit reader class. Its purpose is to provide unified interface for reading and writing.
        You can determine if you are reading from a stream by calling Stream::IsReading inside your templated serialize method.
        This is evaluated at compile time, letting the compiler generate optimized serialize functions without the hassle of maintaining separate read and write functions.
        IMPORTANT: Generally, you don't call methods on this class directly. Use the serialize_* macros instead.
        @see BitReader
     */

    class ReadStream : public BaseStream
    {
    public:

        enum { IsWriting = 0 };
        enum { IsReading = 1 };

        ReadStream() : m_refusal( REFUSAL_NONE ) {}

        /**
            Point the stream at a new buffer.
            This is the re-initialization that clears a failed stream: a stream that has refused a read refuses every later read until it is re-initialized or discarded.
            @see ReadStream::Fail
         */

        void Initialize( const uint8_t * buffer, int64_t bytes )
        {
            // U7: a count that does not fit the cursor is misuse on read. judged
            // before the reader multiplies, and the reader left empty
            if ( !byte_count_fits_reader( bytes ) )
            {
                m_reader.Initialize( buffer, 0 );
                m_refusal = REFUSAL_NONE;
                Fail( REFUSAL_VALUE_OUT_OF_RANGE );
                return;
            }
            m_reader.Initialize( buffer, bytes );
            m_refusal = REFUSAL_NONE;
        }

        /**
            Read a payload whose allocation carries no slack.
            Initialize requires the allocation behind the buffer to extend at least 8 bytes
            past the data (see BitReader). A packet received into an exactly sized allocation
            does not satisfy that contract. This copies the payload into a destination you
            supply, zeroes the 8 slack bytes, and initializes the stream over the copy.
            destination must hold at least bytes + 8. The library allocates nothing.
            The destination is yours: it must outlive the stream and must not change
            while the stream is reading it.
            A destination that is too small is refused in every build, with no assertion (a reader
            never traps, IMPLEMENTING.md U7 and U16): nothing is copied, and the stream is left
            failed as value_out_of_range. The same check covers a negative bytes.
            The C twin is serialize_read_stream_init_padded.
            @returns True if the stream is ready to read, false if the destination was too small.
         */

        bool InitializePadded( uint8_t * destination, int64_t destination_bytes, const uint8_t * data, int64_t bytes )
        {
            serialize_assert( destination );
            // IMPLEMENTING.md U7 and U16: a reader never traps. A negative byte count, a count
            // whose bit length does not fit the cursor, or a declared size the destination
            // cannot hold with its 8 bytes of slack, is caller misuse on read and refuses as
            // value_out_of_range, with no assertion. the count is judged before the copy
            if ( !byte_count_fits_reader( bytes ) || destination_bytes < 8 || destination_bytes - 8 < bytes )
            {
                m_reader.Initialize( destination, 0 );
                m_refusal = REFUSAL_NONE;
                Fail( REFUSAL_VALUE_OUT_OF_RANGE );
                return false;
            }
            if ( bytes > 0 )
            {
                serialize_assert( data );
                memcpy( destination, data, static_cast<size_t>( bytes ) );
            }
            uint64_t slack = 0;
            memcpy( destination + bytes, &slack, 8 );
            m_reader.Initialize( destination, bytes );
            m_refusal = REFUSAL_NONE;
            return true;
        }

        /**
            Read stream constructor.
            @param buffer The buffer to read from.
            @param bytes The number of bytes of packet data to read. IMPORTANT: the underlying allocation must extend at least 8 bytes past the end of the data, because the bit reader loads 64 bit windows at byte granularity. See BitReader for details. For an exactly sized allocation, use InitializePadded.
         */

        ReadStream( const uint8_t * buffer, int64_t bytes ) : m_reader( buffer, byte_count_fits_reader( bytes ) ? bytes : 0 ), m_refusal( REFUSAL_NONE )
        {
            // U7: same check as Initialize, including a count that is too large for the cursor
            if ( !byte_count_fits_reader( bytes ) )
                Fail( REFUSAL_VALUE_OUT_OF_RANGE );
        }

        /**
            Refuse the read in progress and latch the stream into the failed state.
            Failure is terminal: the first refused read poisons the reader's position, and every later read on this stream fails, consuming no bits and writing no destination. The failure persists until the stream is re-initialized onto a new buffer, or discarded. Every refusal on this stream goes through here, including refusals decided outside the stream — a malformed string payload, an int_relative reconstruction outside the domain — which reach it through serialize::serialize_fail.
            The stream keeps the FIRST reason: the later reads a latched stream refuses are echoes of it, and report nothing new.
            @param refusal Why the read was refused, from the closed list in STANDARD.md. REFUSAL_NONE, or a value outside the list, records REFUSAL_REJECTED (U14): a refused stream never reports none.
            @returns Always false, so a refusing read reads `return Fail( reason );`.
            @see BitReader::PoisonPosition
            @see serialize::serialize_fail
         */

        SERIALIZE_ALWAYS_INLINE bool Fail( Refusal refusal )
        {
            // STANDARD.md, "Refusal reasons", and IMPLEMENTING.md U14: a refusal with no reason, or a reason outside
            // the closed list, is the caller refusing without saying why, and records rejected. Never an assertion
            // and never none: a refused stream that reported none would be relabelled past_end by the next read
            if ( refusal == REFUSAL_NONE || unsigned( refusal ) >= unsigned( REFUSAL_NUM_REASONS ) )
            {
                refusal = REFUSAL_REJECTED;
            }
            // the first reason wins, and it is recorded whatever the position: a stream initialized over a negative byte count is past its end before any read, and must still report why it refused
            if ( m_refusal == REFUSAL_NONE )
            {
                m_refusal = refusal;
            }
            m_reader.PoisonPosition();
            return false;
        }

        /**
            Why did this stream refuse?
            @returns The reason for the first refused read since the stream was initialized, or REFUSAL_NONE if nothing has been refused.
            @see serialize::refusal_name
         */

        Refusal GetRefusal() const
        {
            return m_refusal;
        }

        /**
            Read the end of the object (read).
            STANDARD.md, "end": the object ends at the bit index after its last field, and the stream must end there too. The unused bits of the final byte must be zero, which is what a conforming writer leaves there, and no whole byte may follow. A read stream initialized with exactly the bytes a writer reported (GetBytesProcessed) passes; anything else was not produced by a conforming writer for this object.
            Like every read, this consults the failure state first: a failed stream refuses its end too.
            @returns True if the stream ends exactly here, false otherwise.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeEnd()
        {
            if ( m_reader.WouldReadPastEnd( 0 ) )
                return Fail( REFUSAL_PAST_END );
            const int64_t remaining = m_reader.GetBitsRemaining();
            if ( remaining >= 8 )
                return Fail( REFUSAL_TRAILING_DATA );
            // fewer than 8 bits remain here, so this is all of them: the final byte's padding
            const int paddingBits = int( remaining % 8 );
            if ( paddingBits > 0 )
            {
                const uint32_t padding = m_reader.ReadBits( paddingBits );
                if ( padding != 0 )
                    return Fail( REFUSAL_NONZERO_PADDING );
            }
            return true;
        }

        /**
            Serialize an integer (read).
            @param value The integer value read is stored here. It is guaranteed to be in [min,max] if this function succeeds.
            @param min The minimum allowed value.
            @param max The maximum allowed value.
            @returns Returns true if the serialize succeeded and the value is in the correct range. False otherwise.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeInteger( int32_t & value, int32_t min, int32_t max )
        {
            // IMPLEMENTING.md U7 and U16: a declaration with min > max is caller misuse on read, refused before any bits move, never asserted and never read as a range that wraps. Through Fail, so a failed stream keeps its first reason
            if ( min > max )
                return Fail( REFUSAL_VALUE_OUT_OF_RANGE );
            const int bits = bits_required( static_cast<uint32_t>( min ), static_cast<uint32_t>( max ) );
            // the past-end check comes before the degenerate case so a failed stream refuses a zero bit read too: poisoning the position is what makes WouldReadPastEnd answer true for every bit count
            if ( m_reader.WouldReadPastEnd( bits ) )
                return Fail( REFUSAL_PAST_END );
            if ( bits == 0 )
            {
                value = min;                // degenerate range: the value IS the range
                return true;
            }
            uint32_t unsigned_value = m_reader.ReadBits( bits );
            // the read side range rule, and the ONLY place it lives at this width: the offset is compared against the span in the unsigned domain, which cannot overflow on hostile input, and the value formed from an accepted offset is in [min,max] by construction. A second check on the decoded value behind this one is unreachable, and a rule guarded twice is a rule no negative control can measure
            if ( unsigned_value > uint32_t(max) - uint32_t(min) )
                return Fail( REFUSAL_VALUE_OUT_OF_RANGE );
            // add in the unsigned domain: unsigned_value + min overflows signed arithmetic when the range is wider than 2^31
            value = int32_t( unsigned_value + uint32_t(min) );
            return true;
        }

        /**
            Serialize a 64 bit integer (read).
            @param value The integer value read is stored here. It is guaranteed to be in [min,max] if this function succeeds.
            @param min The minimum allowed value.
            @param max The maximum allowed value.
            @returns Returns true if the serialize succeeded and the value is in the correct range. False otherwise.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeInteger64( int64_t & value, int64_t min, int64_t max )
        {
            if ( min > max )                // U7 and U16, see SerializeInteger
                return Fail( REFUSAL_VALUE_OUT_OF_RANGE );
            const int bits = bits_required64( uint64_t(min), uint64_t(max) );
            // the past-end check comes before the degenerate case so a failed stream refuses a zero bit read too
            if ( m_reader.WouldReadPastEnd( bits ) )
                return Fail( REFUSAL_PAST_END );
            if ( bits == 0 )
            {
                value = min;                // degenerate range: the value IS the range
                return true;
            }
            uint64_t unsigned_value;
            if ( bits <= 32 )
            {
                unsigned_value = m_reader.ReadBits( bits );
            }
            else
            {
                // low dword first, then the high remainder: same convention as serialize_bits and serialize_uint64
                const uint32_t lo = m_reader.ReadBits( 32 );
                const uint32_t hi = m_reader.ReadBits( bits - 32 );
                unsigned_value = ( uint64_t(hi) << 32 ) | lo;
            }
            // the read side range rule at this width, and the only place it lives. See SerializeInteger
            if ( unsigned_value > uint64_t(max) - uint64_t(min) )
                return Fail( REFUSAL_VALUE_OUT_OF_RANGE );
            // add in the unsigned domain: unsigned_value + min overflows signed arithmetic when the range is wider than 2^63
            value = int64_t( unsigned_value + uint64_t(min) );
            return true;
        }

        /**
            Serialize a 128 bit integer (read).
            @param value The integer value read is stored here. It is guaranteed to be in [min,max] if this function succeeds.
            @param min The minimum allowed value.
            @param max The maximum allowed value.
            @returns Returns true if the serialize succeeded and the value is in the correct range. False otherwise.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeInteger128( int128_t & value, int128_t min, int128_t max )
        {
            if ( min > max )                // U7 and U16, see SerializeInteger
                return Fail( REFUSAL_VALUE_OUT_OF_RANGE );
            const int bits = bits_required128( uint128_t(min), uint128_t(max) );
            // the past-end check comes before the degenerate case so a failed stream refuses a zero bit read too
            if ( m_reader.WouldReadPastEnd( bits ) )
                return Fail( REFUSAL_PAST_END );
            if ( bits == 0 )
            {
                value = min;                // degenerate range: the value IS the range, on the 128 bit width exactly as on the narrower ones
                return true;
            }
            // 32 bit groups, least significant first: the same convention as the write path
            uint32_t group0 = 0;
            uint32_t group1 = 0;
            uint32_t group2 = 0;
            uint32_t group3 = 0;
            if ( bits <= 32 )
            {
                group0 = m_reader.ReadBits( bits );
            }
            else if ( bits <= 64 )
            {
                group0 = m_reader.ReadBits( 32 );
                group1 = m_reader.ReadBits( bits - 32 );
            }
            else if ( bits <= 96 )
            {
                group0 = m_reader.ReadBits( 32 );
                group1 = m_reader.ReadBits( 32 );
                group2 = m_reader.ReadBits( bits - 64 );
            }
            else
            {
                group0 = m_reader.ReadBits( 32 );
                group1 = m_reader.ReadBits( 32 );
                group2 = m_reader.ReadBits( 32 );
                group3 = m_reader.ReadBits( bits - 96 );
            }
            const uint128_t unsigned_value = ( uint128_t( group3 ) << 96 ) | ( uint128_t( group2 ) << 64 ) | ( uint128_t( group1 ) << 32 ) | uint128_t( group0 );
            // the read side range rule at this width, and the only place it lives. See SerializeInteger
            if ( unsigned_value > uint128_t(max) - uint128_t(min) )
                return Fail( REFUSAL_VALUE_OUT_OF_RANGE );
            // add in the unsigned domain: unsigned_value + min overflows signed arithmetic when the range is wider than 2^127
            value = int128_t( unsigned_value + uint128_t(min) );
            return true;
        }

        /**
            Serialize a number of bits (read).
            @param value The integer value read is stored here. Will be in range [0,(1<<bits)-1].
            @param bits The number of bits to read in [1,32].
            @returns Returns true if the serialize read succeeded, false otherwise.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeBits( uint32_t & value, int bits )
        {
            // IMPLEMENTING.md U16: a bit count outside [1,32] is a bad declaration, refused on read before any bits move
            if ( bits <= 0 || bits > 32 )
                return Fail( REFUSAL_VALUE_OUT_OF_RANGE );
            if ( m_reader.WouldReadPastEnd( bits ) )
                return Fail( REFUSAL_PAST_END );
            uint32_t read_value = m_reader.ReadBits( bits );
            value = read_value;
            return true;
        }

        /**
            Serialize an array of bytes (read).
            IMPORTANT: on a refused read the caller's buffer contents are unspecified. The unwritten-destination rule covers scalar reads; a read into a caller-owned buffer is excluded, and this copy path is not restructured for it.
            @param data Array of bytes to read.
            @param bytes The number of bytes to read.
            @returns Returns true if the serialize read succeeded. False otherwise.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeBytes( uint8_t * data, int64_t bytes )
        {
            if ( bytes < 0 )
                return Fail( REFUSAL_VALUE_OUT_OF_RANGE );
            if ( data == NULL && bytes > 0 )
                return Fail( REFUSAL_VALUE_OUT_OF_RANGE );
            // the align is what refuses on a failed stream: a poisoned position reads past the end at every align width
            if ( !SerializeAlign() )
                return false;
            // compare in bytes rather than bits, consistent with the 64 bit bookkeeping
            if ( bytes > m_reader.GetBitsRemaining() / 8 )
                return Fail( REFUSAL_PAST_END );
            m_reader.ReadBytes( data, bytes );
            return true;
        }

        /**
            Serialize an align (read).
            @returns Returns true if the serialize read succeeded. False otherwise.
         */

        SERIALIZE_ALWAYS_INLINE bool SerializeAlign()
        {
            const int alignBits = m_reader.GetAlignBits();
            if ( m_reader.WouldReadPastEnd( alignBits ) )
                return Fail( REFUSAL_PAST_END );
            if ( !m_reader.ReadAlign() )
                return Fail( REFUSAL_NONZERO_PADDING );
            return true;
        }

        /**
            If we were to read an align right now, how many bits would we need to read?
            @returns The number of zero pad bits required to achieve byte alignment in [0,7].
         */

        int GetAlignBits() const
        {
            return m_reader.GetAlignBits();
        }

        /**
            Get number of bits read so far.
            @returns Number of bits read.
         */

        int64_t GetBitsProcessed() const
        {
            return m_reader.GetBitsRead();
        }

        /**
            How many bytes have been read so far?
            @returns Number of bytes read. Effectively this is the number of bits read, rounded up to the next byte where necessary.
         */

        int64_t GetBytesProcessed() const
        {
            // +7 fits. byte_count_fits_reader leaves 8 bits above the bit count, and poison uses one of them
            return ( m_reader.GetBitsRead() + 7 ) / 8;
        }

        /**
            How many bits are still available to read?
            This lets a caller check once that a fixed size run of reads fits, instead of relying on the past-end check in each read. A failed stream answers negative, because its position is poisoned past the end of the buffer, so a guard of the form GetBitsRemaining() < bits refuses a failed stream for every bit count, zero included.
            @returns The number of bits still available to read. Negative once the stream has failed.
            @see BitReader::GetBitsRemaining
         */

        int64_t GetBitsRemaining() const
        {
            return m_reader.GetBitsRemaining();
        }

    private:

        template <typename Stream> friend struct StreamRefusal;

        BitReader m_reader;             ///< The bit reader used for all bitpacked read operations.
        Refusal m_refusal;              ///< The first refusal since the stream was initialized. Written only on the refusal path.
    };

    /**
        Stream class for estimating how many bits it would take to serialize something.
        This class acts like a bit writer (IsWriting is 1, IsReading is 0), but instead of writing data, it counts how many bits would be written.
        Note that when the serialization includes alignment to byte (see MeasureStream::SerializeAlign), this is an estimate and not an exact measurement. The estimate is guaranteed to be conservative.
        @see BitWriter
        @see BitReader
     */

    class MeasureStream : public BaseStream
    {
    public:

        enum { IsWriting = 1 };
        enum { IsReading = 0 };

        /**
            Measure stream constructor.
         */

        explicit MeasureStream() : m_bitsWritten(0) {}

        /**
            Serialize an integer (measure).
            @param value The integer value to write. Not actually used or checked.
            @param min The minimum value.
            @param max The maximum value.
            @returns Always returns true. All checking is performed by debug asserts only on measure.
         */

        bool SerializeInteger( int32_t value, int32_t min, int32_t max )
        {
            (void) value;
            serialize_assert( min <= max );
            serialize_assert( value >= min );
            serialize_assert( value <= max );
            const int bits = bits_required( static_cast<uint32_t>( min ), static_cast<uint32_t>( max ) );
            m_bitsWritten += bits;
            return true;
        }

        /**
            Serialize a 64 bit integer (measure).
            @param value The integer value to write. Not actually used or checked.
            @param min The minimum value.
            @param max The maximum value.
            @returns Always returns true. All checking is performed by debug asserts only on measure.
         */

        bool SerializeInteger64( int64_t value, int64_t min, int64_t max )
        {
            (void) value;
            serialize_assert( min <= max );
            serialize_assert( value >= min );
            serialize_assert( value <= max );
            const int bits = bits_required64( uint64_t(min), uint64_t(max) );
            m_bitsWritten += bits;
            return true;
        }

        /**
            Serialize a 128 bit integer (measure).
            @param value The integer value to measure. Not actually used or checked beyond the debug asserts.
            @param min The minimum value.
            @param max The maximum value.
            @returns Always returns true. All checking is performed by debug asserts on write.
         */

        bool SerializeInteger128( int128_t value, int128_t min, int128_t max )
        {
            (void) value;
            serialize_assert( min <= max );
            serialize_assert( value >= min );
            serialize_assert( value <= max );
            const int bits = bits_required128( uint128_t(min), uint128_t(max) );
            m_bitsWritten += bits;
            return true;
        }

        /**
            Serialize a number of bits (write).
            @param value The unsigned integer value to serialize. Not actually used or checked.
            @param bits The number of bits to write in [1,32].
            @returns Always returns true. All checking is performed by debug asserts on write.
         */

        bool SerializeBits( uint32_t value, int bits )
        {
            (void) value;
            serialize_assert( bits > 0 );
            serialize_assert( bits <= 32 );
            m_bitsWritten += bits;
            return true;
        }

        /**
            Serialize an array of bytes (measure).
            @param data Array of bytes to 'write'. Not actually used.
            @param bytes The number of bytes to 'write'.
            @returns Always returns true. All checking is performed by debug asserts on write.
         */

        bool SerializeBytes( const uint8_t * data, int64_t bytes )
        {
            (void) data;
            serialize_assert( bytes >= 0 );
            SerializeAlign();
            m_bitsWritten += bytes * 8;
            return true;
        }

        /**
            Serialize an align (measure).
            @returns Always returns true. All checking is performed by debug asserts on write.
         */

        bool SerializeAlign()
        {
            const int alignBits = GetAlignBits();
            m_bitsWritten += alignBits;
            return true;
        }

        /**
            Serialize the end of the object (measure).
            Costs nothing: the unused bits of the final byte are already inside the byte rounding every caller applies to a bit count.
            @returns Always returns true.
         */

        bool SerializeEnd()
        {
            return true;
        }

        /**
            If we were to write an align right now, how many bits would be required?
            IMPORTANT: Since the number of bits required for alignment depends on where an object is written in the final bit stream, this measurement is conservative.
            @returns Always returns worst case 7 bits.
         */

        int GetAlignBits() const
        {
            return 7;
        }

        /**
            Get number of bits written so far.
            @returns Number of bits written.
         */

        int64_t GetBitsProcessed() const
        {
            return m_bitsWritten;
        }

        /**
            How many bytes have been written so far?
            @returns Number of bytes written.
         */

        int64_t GetBytesProcessed() const
        {
            return ( m_bitsWritten + 7 ) / 8;
        }

    private:

        int64_t m_bitsWritten;          ///< Counts the number of bits written.
    };

    /**
        Routes a refusal to the stream it happened on.
        Some refusals are decided outside the stream: a value out of range after the caller's own narrowing, a malformed string payload, an int_relative reconstruction outside the domain. Those still have to latch the stream, because failure is terminal. Serialize functions are templated over the stream and compile for all three, and only a read stream has a failure state, so the primary template is the no-op a write or measure needs — neither of which ever refuses.
        A custom stream type gets the primary template and no latch, which is correct for a stream that cannot fail and is the caller's business otherwise.
     */

    /**
        Is there room in a write stream for a field of field_bits, then an align, then bytes of payload? IMPLEMENTING.md U10: a write checks room for the whole operation before it writes any of it, so no length or align bits land ahead of the payload that does not fit.
        Only a WriteStream has a capacity; a measure or read stream answers true. Used by the write side debug assertions only: release builds check nothing on write.
        @param stream The stream about to write.
        @param field_bits Bits written before the align.
        @param bytes Payload bytes written after the align.
        @returns True if the whole operation fits.
     */

    template <typename Stream> inline bool serialize_write_has_room( const Stream & stream, int64_t field_bits, int64_t bytes )
    {
        (void) stream; (void) field_bits; (void) bytes;
        return true;
    }

    inline bool serialize_write_has_room( const WriteStream & stream, int64_t field_bits, int64_t bytes )
    {
        const int64_t index = stream.GetBitsProcessed() + field_bits;
        const int64_t align = ( 8 - ( index % 8 ) ) % 8;
        return bytes >= 0 && field_bits >= 0 && uint64_t( field_bits ) + uint64_t( align ) + uint64_t( bytes ) * 8 <= uint64_t( stream.GetBitsAvailable() );
    }

    template <typename Stream> struct StreamRefusal
    {
        static SERIALIZE_ALWAYS_INLINE bool Fail( Stream &, Refusal ) { return false; }
        static SERIALIZE_ALWAYS_INLINE bool IsFailed( const Stream & ) { return false; }
        static SERIALIZE_ALWAYS_INLINE bool Latch( Stream & ) { return false; }
    };

    template <> struct StreamRefusal<ReadStream>
    {
        static SERIALIZE_ALWAYS_INLINE bool Fail( ReadStream & stream, Refusal refusal ) { return stream.Fail( refusal ); }
        static SERIALIZE_ALWAYS_INLINE bool IsFailed( const ReadStream & stream ) { return stream.m_reader.WouldReadPastEnd( 0 ); }
        static SERIALIZE_ALWAYS_INLINE bool Latch( ReadStream & stream ) { return stream.Fail( REFUSAL_REJECTED ); }
    };

    /**
        Refuse the read in progress on this stream.
        @param stream The stream the refusal happened on.
        @param refusal Why the read was refused, from the closed list in STANDARD.md. On a read stream, REFUSAL_NONE or a value outside the list records REFUSAL_REJECTED (U14).
        @returns Always false, so a refusing read reads `return serialize::serialize_fail( stream, reason );`.
        @see ReadStream::Fail
     */

    template <typename Stream> SERIALIZE_ALWAYS_INLINE bool serialize_fail( Stream & stream, Refusal refusal )
    {
        return StreamRefusal<Stream>::Fail( stream, refusal );
    }

    /**
        Has this stream latched into the failed state?
        Only a read stream has a failure state; write and measure streams answer false.
        @param stream The stream to inspect.
        @returns True if the stream is a read stream whose position has been poisoned by a prior failure.
     */

    template <typename Stream> SERIALIZE_ALWAYS_INLINE bool serialize_stream_failed( const Stream & stream )
    {
        return StreamRefusal<Stream>::IsFailed( stream );
    }

    /**
        Latch this stream into the failed state after a nested object refused.
        Used when a nested object's own Serialize returns false, or returns true on a stream that failed inside it. The first reason wins: if an inner primitive already refused, or the callback refused through serialize_reject, that reason is kept. If the callback returned false on its own, with nothing latched, the stream records REFUSAL_REJECTED: the bytes were well formed and the caller refused the value they carry. Either way the stream is poisoned and every later read refuses, so no refused read stream ever reports REFUSAL_NONE.
        STANDARD.md, "Refusal reasons", the rejected rule; the latch is modelled in tla/ReadStreamLatch.tla.
        @param stream The stream to latch.
        @returns Always false.
     */

    template <typename Stream> SERIALIZE_ALWAYS_INLINE bool serialize_latch_failure( Stream & stream )
    {
        return StreamRefusal<Stream>::Latch( stream );
    }

#if ( defined( __cplusplus ) && __cplusplus >= 201103L ) || defined( _MSC_VER )
    #define serialize_decoded_fits_destination( decoded_value, value ) serialize::decoded_fits_destination_typed( decoded_value, serialize::DecodedDestination<typename serialize::RemoveReference<decltype( value )>::type>() )
    #define serialize_decoded_bits_fit_destination( decoded_value, bits, value ) serialize::decoded_bits_fit_destination_typed( decoded_value, bits, serialize::DecodedDestination<typename serialize::RemoveReference<decltype( value )>::type>() )
#else
    #define serialize_decoded_fits_destination( decoded_value, value ) serialize::decoded_fits_destination_indexed< sizeof( serialize::decoded_destination_probe( value ) ) >( decoded_value )
    #define serialize_decoded_bits_fit_destination( decoded_value, bits, value ) serialize::decoded_bits_fit_destination_indexed< sizeof( serialize::decoded_destination_probe( value ) ) >( decoded_value, bits )
#endif

    /**
        Serialize integer value (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        min <= max is the legal relation. A degenerate range where min == max costs zero bits: the writer emits nothing, the reader consumes nothing and takes the value from min, and a measure adds zero.
        On read, a refused read leaves value exactly as the caller left it, and fails the stream: every later read on that stream fails too, until the stream is re-initialized.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        On a call that does not refuse, value, min and max are each evaluated exactly once, in every build mode and on every stream, so those arguments may carry a side effect. A refused read does not evaluate value, and leaves it as the caller left it. stream is evaluated once on the path taken.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The integer value to serialize in [min,max]. On read, a value that does not fit the destination is refused and the destination is left unchanged.
        @param min The minimum value.
        @param max The maximum value.
     */

    #define serialize_int( stream, value, min, max )                    \
        do                                                              \
        {                                                               \
            const serialize::IntBounds serialize_macro_bounds_ =        \
                serialize::int32_bounds( (min), (max) );                \
            serialize_assert( Stream::IsReading ||                      \
                serialize_macro_bounds_.low <= serialize_macro_bounds_.high ); \
            serialize_assert( Stream::IsReading || serialize_macro_bounds_.fits ); \
            /* U7 and U16: a bad declaration refuses on read, before any bits move */ \
            if ( Stream::IsReading && !serialize_macro_bounds_.fits )   \
            {                                                           \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                           \
            ::int32_t serialize_macro_int32_value_ = 0;                 \
            if ( Stream::IsWriting )                                    \
            {                                                           \
                serialize_macro_int32_value_ = serialize::converted< ::int32_t>( \
                    serialize::asserted_in_int64_range( value,          \
                        serialize_macro_bounds_.low, serialize_macro_bounds_.high ) ); \
            }                                                           \
            if ( !stream.SerializeInteger( serialize_macro_int32_value_, \
                    serialize::converted< ::int32_t>( serialize_macro_bounds_.low ), \
                    serialize::converted< ::int32_t>( serialize_macro_bounds_.high ) ) ) \
            {                                                           \
                return false;                                           \
            }                                                           \
            if ( Stream::IsReading )                                    \
            {                                                           \
                if ( !serialize_decoded_fits_destination( serialize_macro_int32_value_, value ) ) \
                {                                                       \
                    return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                }                                                       \
                value = serialize::decoded( serialize_macro_int32_value_ );          \
            }                                                           \
        } while (0)

    /**
        Serialize a 64 bit integer value (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        The full 64 bit range is supported, and the minimal number of bits for [min,max] is used on the wire.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        On a call that does not refuse, value, min and max are each evaluated exactly once, in every build mode and on every stream, so those arguments may carry a side effect. A refused read does not evaluate value, and leaves it as the caller left it. stream is evaluated once on the path taken.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The 64 bit integer value to serialize in [min,max].
        @param min The minimum value.
        @param max The maximum value.
     */

    #define serialize_int64( stream, value, min, max )                  \
        do                                                              \
        {                                                               \
            const serialize::IntBounds serialize_macro_bounds_ =        \
                serialize::int64_bounds( (min), (max) );                \
            serialize_assert( Stream::IsReading || serialize_macro_bounds_.fits ); \
            serialize_assert( Stream::IsReading ||                      \
                serialize_macro_bounds_.low <= serialize_macro_bounds_.high ); \
            /* U16: a bound that does not fit int64 refuses on read before any bits move */ \
            if ( Stream::IsReading && !serialize_macro_bounds_.fits )   \
            {                                                           \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                           \
            ::int64_t serialize_macro_int64_value_ = 0;                 \
            if ( Stream::IsWriting )                                    \
            {                                                           \
                serialize_macro_int64_value_ = serialize::converted< ::int64_t>( \
                    serialize::asserted_in_int64_range( value,          \
                        serialize_macro_bounds_.low, serialize_macro_bounds_.high ) ); \
            }                                                           \
            if ( !stream.SerializeInteger64( serialize_macro_int64_value_, \
                    serialize_macro_bounds_.low, serialize_macro_bounds_.high ) ) \
            {                                                           \
                return false;                                           \
            }                                                           \
            if ( Stream::IsReading )                                    \
            {                                                           \
                if ( !serialize_decoded_fits_destination( serialize_macro_int64_value_, value ) ) \
                {                                                       \
                    return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                }                                                       \
                value = serialize::decoded( serialize_macro_int64_value_ );          \
            }                                                           \
        } while (0)

    /**
        Serialize a ranged 128 bit integer to the stream (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        The value is serialized as an offset from min in the minimal number of bits for the range, exactly as serialize_int and serialize_int64 do at their widths, and the bounds are runtime values. Where the range fits 64 bits or fewer the bytes are identical to serialize_int64 over the same bounds.
        min <= max is the legal relation here exactly as on the narrower widths, in every build mode. A degenerate range where min == max costs zero bits: the writer emits nothing, the reader consumes nothing and takes the value from min, and a measure adds zero.
        The bounds and value are serialize::int128_t, which exists on every platform: native __int128 where the compiler provides it, the emulated pair where it doesn't. The bit count comes from the runtime serialize::bits_required128, so this works on pure MSVC — unlike the compile time serialize::BitsRequired128, which needs native __int128.
        **Do not confuse this with serialize_uint128**, which is not ranged — it is a raw 128 bit field and always costs 128 bits.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The 128 bit integer value to serialize, in [min,max].
        @param min The minimum value.
        @param max The maximum value.
     */

    #define serialize_int128( stream, value, min, max )                                             \
        do                                                                                          \
        {                                                                                           \
            serialize_assert( Stream::IsReading || serialize::int128_bounds_fit( (min), (max) ) ); \
            serialize_assert( Stream::IsReading || serialize::int128_t(min) <= serialize::int128_t(max) ); \
            /* U16: a bound that does not fit int128 refuses on read before any bits move */ \
            if ( Stream::IsReading && !serialize::int128_bounds_fit( (min), (max) ) )        \
            {                                                                                       \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                                                       \
            serialize::int128_t serialize_macro_int128_value_ = 0;                                                   \
            if ( Stream::IsWriting )                                                                \
            {                                                                                       \
                serialize_assert( serialize::value_in_int128_range( value, serialize::int128_t(min), serialize::int128_t(max) ) ); \
                serialize_macro_int128_value_ = serialize::int128_t( value );                                        \
            }                                                                                       \
            if ( !stream.SerializeInteger128( serialize_macro_int128_value_, serialize::int128_t( min ), serialize::int128_t( max ) ) ) \
            {                                                                                       \
                return false;                                                                       \
            }                                                                                       \
            if ( Stream::IsReading )                                                                \
            {                                                                                       \
                if ( !serialize_decoded_fits_destination( serialize_macro_int128_value_, value ) )                  \
                {                                                                                   \
                    return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                }                                                                                   \
                value = serialize::decoded( serialize_macro_int128_value_ );                                     \
            }                                                                                       \
        } while (0)

    /**
        Serialize bits to the stream (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        On a call that does not refuse, value and bits are each evaluated exactly once, in every build mode and on every stream, so those arguments may carry a side effect. A refused read does not evaluate value, and leaves it as the caller left it. stream may be evaluated more than once: the path wider than 32 bits names it twice, so pass the stream variable itself.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The unsigned integer value to serialize. Must be in [0,(1\<\<bits)-1]; a wider value is caller error, debug asserted before the macro narrows it to the group width. On read, the field is a bit pattern: it is accepted when the low bits bits of value's two's complement value equal the bits read (ff ff ff ff in 32 bits reads into an int32_t as -1), and otherwise refused with value left unchanged. Writing a negative value stays caller error.
        @param bits The number of bits to serialize in [1,64].
     */

    #define serialize_bits( stream, value, bits )                     \
        do                                                              \
        {                                                               \
            const int serialize_macro_bits_ = serialize::bit_count( bits ); \
            serialize_assert( Stream::IsReading || serialize_macro_bits_ > 0 ); \
            /* U16: a bad bit count refuses on read before any bits move */ \
            if ( Stream::IsReading && serialize_macro_bits_ <= 0 )      \
            {                                                           \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                           \
            if ( serialize_macro_bits_ <= 32 )                          \
            {                                                           \
                ::uint32_t serialize_macro_uint32_value_ = 0;           \
                if ( Stream::IsWriting )                                \
                {                                                       \
                    serialize_macro_uint32_value_ = serialize::converted< ::uint32_t>( \
                        serialize::asserted_fits_in_bits( value, serialize_macro_bits_ ) ); \
                }                                                       \
                if ( !stream.SerializeBits( serialize_macro_uint32_value_, serialize_macro_bits_ ) ) \
                {                                                       \
                    return false;                                       \
                }                                                       \
                if ( Stream::IsReading )                                \
                {                                                       \
                    if ( !serialize_decoded_bits_fit_destination( serialize_macro_uint32_value_, serialize_macro_bits_, value ) ) \
                    {                                                   \
                        return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                    }                                                   \
                    value = serialize::decoded( serialize_macro_uint32_value_ );     \
                }                                                       \
            }                                                           \
            else                                                        \
            {                                                           \
                ::uint32_t serialize_macro_hi_ = 0, serialize_macro_lo_ = 0; \
                if ( Stream::IsWriting )                                \
                {                                                       \
                    const ::uint64_t serialize_macro_uint64_value_ = serialize::converted< ::uint64_t>( \
                        serialize::asserted_fits_in_bits( value, serialize_macro_bits_ ) ); \
                    serialize_macro_lo_ = ::uint32_t( serialize_macro_uint64_value_ & 0xFFFFFFFF ); \
                    serialize_macro_hi_ = ::uint32_t( serialize_macro_uint64_value_ >> 32 ); \
                }                                                       \
                if ( !stream.SerializeBits( serialize_macro_lo_, 32 ) ) \
                {                                                       \
                    return false;                                       \
                }                                                       \
                if ( !stream.SerializeBits( serialize_macro_hi_, serialize_macro_bits_ - 32 ) ) \
                {                                                       \
                    return false;                                       \
                }                                                       \
                if ( Stream::IsReading )                                \
                {                                                       \
                    const ::uint64_t serialize_macro_ranged_value_ = ( ::uint64_t(serialize_macro_hi_) << 32 ) | serialize_macro_lo_; \
                    if ( !serialize_decoded_bits_fit_destination( serialize_macro_ranged_value_, serialize_macro_bits_, value ) ) \
                    {                                                   \
                        return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                    }                                                   \
                    value = serialize::decoded( serialize_macro_ranged_value_ ); \
                }                                                       \
            }                                                           \
        } while (0)


    /**
        Serialize a boolean value to the stream (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The boolean value to serialize.
     */

    #define serialize_bool( stream, value )                             \
        do                                                              \
        {                                                               \
            ::uint32_t serialize_macro_uint32_bool_value_ = 0;                           \
            if ( Stream::IsWriting )                                    \
            {                                                           \
                serialize_macro_uint32_bool_value_ = ( value ) ? 1 : 0;                  \
            }                                                           \
            serialize_bits( stream, serialize_macro_uint32_bool_value_, 1 );             \
            if ( Stream::IsReading )                                    \
            {                                                           \
                value = serialize_macro_uint32_bool_value_ ? true : false;               \
            }                                                           \
        } while (0)

#if !SERIALIZE_NO_FLOAT
    template <typename Stream> SERIALIZE_ALWAYS_INLINE bool serialize_float_internal( Stream & stream, float & value )
    {
        uint32_t int_value = 0;
        if ( Stream::IsWriting )
        {
            memcpy( reinterpret_cast<char*>( &int_value ), &value, 4 );
            // STANDARD.md, "float": the format carries finite values only. Writing NaN or an
            // infinity is the caller's contract violation, asserted like an out of range int
            serialize_assert( float_bits_are_finite( int_value ) );
        }
        if ( !stream.SerializeBits( int_value, 32 ) )
        {
            return false;                   // a refused read leaves value exactly as the caller left it
        }
        if ( Stream::IsReading )
        {
            // the read side finite rule at this width, and the only place it lives: NaN with any
            // payload or sign, and both infinities, are refused before the destination is written.
            // -0 and the subnormals are finite and pass bit exact
            if ( !float_bits_are_finite( int_value ) )
            {
                return serialize_fail( stream, REFUSAL_NON_FINITE_FLOAT );
            }
            memcpy( reinterpret_cast<char*>( &value ), &int_value, 4 );
        }
        return true;
    }

    /**
        Serialize floating point value (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The float value to serialize.
     */

    #define serialize_float( stream, value )                                        \
        do                                                                          \
        {                                                                           \
            if ( !serialize::serialize_float_internal( stream, value ) )            \
            {                                                                       \
                return false;                                                       \
            }                                                                       \
        } while (0)

    /**
        Derive the compressed float wire constants from a (min,max,res) declaration.
        This is the derivation serialize_compressed_float performs on every call, exposed so it can be paid once instead: the constants depend only on the declaration, never on the value, so a schema compiler runs the same derivation at code generation time and passes the results to serialize_compressed_float_precomputed at every call site.
        serialize_compressed_float itself derives with exactly this function and forwards to exactly that entry point, so the two entry points are wire identical by construction.
        A declaration whose delta = max - min, or whose delta / res, is not finite in float32 is non-conforming (STANDARD.md, adopted 2026-08-15) and asserts in debug builds: this is the write and measure trap (U9). serialize_compressed_float on a read stream checks the same declaration first and refuses it as value_out_of_range before calling this function (U7, U16).
        @param min The minimum float value. Must be less than max.
        @param max The maximum float value.
        @param res The resolution the float value is quantized to.
        @param max_integer_value The quantization step count: ceil( ( max - min ) / res ), clamped to [1,4294967040]. Values quantize to integers in [0,max_integer_value].
        @param bits The wire width: bits_required( 0, max_integer_value ), the number of bits a quantized value occupies on the wire, in [1,32].
        @param delta The range width max - min, computed in float32. The quantization arithmetic is pinned to float32, so the wire depends on this exact value, not on the real-number difference.
     */

    inline void serialize_compressed_float_params( float min, float max, float res, uint32_t & max_integer_value, int & bits, float & delta )
    {
        serialize_assert( min < max && res > 0 );

        delta = max - min;
        SERIALIZE_FLOAT_FORCE_ROUND( delta );

        float values = delta / res;
        SERIALIZE_FLOAT_FORCE_ROUND( values );

        // a declaration whose delta or values is not finite in float32 is non-conforming
        // (STANDARD.md, adopted 2026-08-15) -- assert in debug, per the writer-trusted model.
        // finiteness is tested on the bits (see float_is_finite), so no floating point
        // comparison, isfinite or new include is needed.
        serialize_assert( float_is_finite( delta ) );
        serialize_assert( float_is_finite( values ) );

        // clamp so the uint32_t cast below is defined even for pathological delta / res (the !>= form also catches NaN)
        if ( !( values >= 1.0f ) )
        {
            values = 1.0f;
        }
        else if ( values > 4294967040.0f )      // largest float below 2^32
        {
            values = 4294967040.0f;
        }

        max_integer_value = static_cast<uint32_t>( ceil(values) );

        bits = bits_required( 0, max_integer_value );
    }

    /**
        Serialize compressed floating point value from precomputed wire constants (read/write/measure).
        The audited home of the compressed float quantization arithmetic. serialize_compressed_float derives its constants per call and forwards here; generated code passes constants a schema compiler derived at generation time with the same arithmetic as serialize::serialize_compressed_float_params, skipping the per-field divide, clamp, ceil and bits_required. The two entry points are wire identical by construction, and test_compressed_float_precomputed_differential holds both, plus a frozen copy of the pre-split function, to byte and bit identity across the declaration corpus.
        On write, the value is clamped into the declared range and quantized; writing a non-finite value is non-conforming and asserts in debug (STANDARD.md). On read, an integer above max_integer_value smuggled into the bit headroom is rejected and the function returns false. A decoded value lies in [min, min + delta], NOT in [min, max]: delta is max - min rounded to float32 and can exceed the span, so over [-1, 16777218] at resolution 1 the top integer decodes to 16777220 (STANDARD.md, compressed_float; the corpus vector compressed-float-top-integer-decodes-above-max-by-delta-rounding).
        The constants must be exactly what serialize_compressed_float_params derives for a conforming declaration — anything else is a caller bug, debug asserted per the writer-trusted model.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The float value to serialize. Written on write/measure, filled in on read.
        @param max_integer_value The quantization step count, in [1,4294967040].
        @param bits The wire width in bits. Must equal serialize::bits_required( 0, max_integer_value ).
        @param delta The range width max - min, in float32.
        @param min The minimum float value of the range.
        @returns True if the serialize succeeded, false if the read data is truncated or encodes an integer above max_integer_value.
     */

    template <typename Stream> bool serialize_compressed_float_precomputed_internal( Stream & stream, float & value, uint32_t max_integer_value, int bits, float delta, float min )
    {
        serialize_assert( Stream::IsReading || ( max_integer_value >= 1 && max_integer_value <= 4294967040u ) );
        serialize_assert( Stream::IsReading || bits == bits_required( 0, max_integer_value ) );
        serialize_assert( Stream::IsReading || delta > 0.0f );
        serialize_assert( Stream::IsReading || float_is_finite( delta ) );          // finite in float32 (Inf - Inf is NaN)

        // IMPLEMENTING.md U7 and U16: on read the same declaration checks refuse as value_out_of_range,
        // before any bits move. A bit count the constants do not derive would read a field of the wrong
        // width and hand back wrong data; a delta that is not positive and finite decodes nothing real
        if ( Stream::IsReading && ( max_integer_value < 1 || max_integer_value > 4294967040u || bits != bits_required( 0, max_integer_value ) || !( delta > 0.0f ) || !float_is_finite( delta ) ) )
        {
            return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
        }

        uint32_t integerValue = 0;

        if ( Stream::IsWriting )
        {
            // writing a non-finite value (NaN, +/-Inf) through compressed_float is
            // non-conforming (STANDARD.md, adopted 2026-08-15) -- assert in debug. in release
            // the clamp below remains the backstop that keeps the uint32 cast defined.
            serialize_assert( float_is_finite( value ) );
            // the declaration's top must decode finite (STANDARD.md, "compressed_float"): the decode
            // of max_integer_value is min + delta rounded once, and [3 * 2^103, FLT_MAX] passes every
            // check on delta and still rounds its top to +inf, so a writer handed max would emit a
            // code every reader refuses. Asserted here, on the write path only: a reader with such
            // a declaration refuses the non-finite decode at runtime instead, in every build
            serialize_assert( float_is_finite( delta + min ) );

            // clamp with the !>= / !<= form so a NaN value is forced into range instead of reaching the uint32 cast below
            float normalizedValue = (value - min) / delta;
            SERIALIZE_FLOAT_FORCE_ROUND( normalizedValue );
            if ( !( normalizedValue >= 0.0f ) )
            {
                normalizedValue = 0.0f;
            }
            else if ( !( normalizedValue <= 1.0f ) )
            {
                normalizedValue = 1.0f;
            }
            // STANDARD.md pins this to float32 with TWO roundings: the product
            // rounds before 0.5 is added. The local plus the barrier are what
            // force that, and neither is optional. Written as one expression, a
            // compiler permitted to contract (clang's default is
            // -ffp-contract=on) emits a single FMA and rounds ONCE -- and that
            // changes the wire. On arm64 at -O2 this quantized 0.005 over
            // [0, 10] at resolution 0.01 to 0 where every conformant runtime
            // writes 1; on x86-64 the same source did not contract and wrote 1,
            // so the goldens (generated on x86) and CI stayed green while
            // Apple Silicon emitted different bytes. The local alone is not
            // enough: under cross-statement contraction (-ffp-contract=fast,
            // GCC's default) the compiler fuses straight through a plain float
            // local, which is how a consumer building this header at ordinary
            // -O2 defaults shipped divergent arm64 wire (issue #92). The
            // barrier closes that: the wire bits are identical under every
            // contraction mode. Do not fold this back into one expression, and
            // do not remove the barrier -- the -ffp-contract=fast test build
            // and the write-side negative control both go red if either
            // rounding is ever lost.
            float scaled = normalizedValue * static_cast<float>( max_integer_value );
            SERIALIZE_FLOAT_FORCE_ROUND( scaled );
            float rounded = scaled + 0.5f;
            SERIALIZE_FLOAT_FORCE_ROUND( rounded );
            integerValue = static_cast<uint32_t>( floor( rounded ) );
            // STANDARD.md: the integer clamp is normative (2026-08-23). Once
            // max_integer_value >= 2^23 the float32 ulp at the top of the range
            // reaches 1, so the rounded sum can exceed max_integer_value itself:
            // the writer emits a code its own reader rejects, or one bit wider
            // than the field. Clamping after the floor closes both; no byte
            // changes for any declaration outside [2^23, 2^24).
            if ( integerValue > max_integer_value )
            {
                integerValue = max_integer_value;
            }
        }

        if ( !stream.SerializeBits( integerValue, bits ) )
        {
            return false;
        }

        if ( Stream::IsReading )
        {
            if ( integerValue > max_integer_value )
            {
                return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
            }
            float normalizedValue = static_cast<float>( integerValue ) / float(max_integer_value);
            SERIALIZE_FLOAT_FORCE_ROUND( normalizedValue );
            // The reader rounds twice for the same reason the writer above does:
            // the product must round to float32 BEFORE min is added, and the
            // local plus the barrier are what force that. Written as one
            // expression, a compiler permitted to contract (clang's default
            // -ffp-contract=on is enough — no -ffast-math required) fuses the
            // multiply and add into a single FMA on arm64 and rounds ONCE. That
            // decodes a float one ulp away from every conformant runtime whenever
            // min is non-zero, so a value read on arm64 and re-encoded produces
            // different wire. The local alone is not enough: under
            // cross-statement contraction (-ffp-contract=fast, GCC's default at
            // every -O level) the compiler fuses straight through it — measured
            // on arm64: 6666/20000 * 200 - 100 fused decodes 0xC2055C29 where
            // every conformant runtime decodes 0xC2055C2A (issues #92/#95). The
            // barrier closes that: the decoded bit patterns are identical under
            // every contraction mode. The conformance vector with min = -100
            // pins them exactly, and the -ffp-contract=fast test build and the
            // read-side negative control both go red if this is ever folded
            // back into one expression or the barrier removed.
            float scaledValue = normalizedValue * delta;
            SERIALIZE_FLOAT_FORCE_ROUND( scaledValue );
            float decodedValue = scaledValue + min;
            SERIALIZE_FLOAT_FORCE_ROUND( decodedValue );
            // STANDARD.md, "compressed_float": the decode must be finite. The integer is in range
            // and every operand is finite, but at the top of a declaration that reaches FLT_MAX the
            // final add can round past it to an infinity: [3 * 2^103, FLT_MAX] at resolution 2^104
            // decodes max_integer_value to +inf. Such a value is refused, never handed back
            uint32_t decoded_bits;
            memcpy( &decoded_bits, &decodedValue, 4 );
            if ( !float_bits_are_finite( decoded_bits ) )
            {
                return serialize_fail( stream, REFUSAL_NON_FINITE_FLOAT );
            }
            value = decodedValue;
        }

        return true;
    }

    template <typename Stream> bool serialize_compressed_float_internal( Stream & stream, float & value, float min, float max, float res )
    {
        // derive the wire constants, then run the one audited home of the quantization
        // arithmetic. this body IS the pre-#82 function, split at the line schema issue
        // mas-bandwidth/schema#82 names: everything that depends only on the declaration
        // lives in serialize_compressed_float_params, everything that touches the value or
        // the wire lives in serialize_compressed_float_precomputed_internal, statement for
        // statement. test_compressed_float_precomputed_differential holds this composition
        // to byte and bit identity against a frozen copy of the original unsplit body.
        //
        // IMPLEMENTING.md U7 and U16: on read, a bad declaration refuses as value_out_of_range
        // before any bits move, and never reaches serialize_compressed_float_params, whose
        // assertions are the write and measure trap (U9). The checks are the params assertions,
        // in the same order, so the divide only runs once min < max and res > 0 hold.
        if ( Stream::IsReading )
        {
            if ( !( min < max && res > 0.0f ) )
            {
                return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
            }
            float declared_delta = max - min;
            SERIALIZE_FLOAT_FORCE_ROUND( declared_delta );
            float declared_values = declared_delta / res;
            SERIALIZE_FLOAT_FORCE_ROUND( declared_values );
            if ( !float_is_finite( declared_delta ) || !float_is_finite( declared_values ) )
            {
                return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
            }
        }
        uint32_t max_integer_value = 0;
        int bits = 0;
        float delta = 0.0f;
        serialize_compressed_float_params( min, max, res, max_integer_value, bits, delta );
        return serialize_compressed_float_precomputed_internal( stream, value, max_integer_value, bits, delta, min );
    }

    /**
        Serialize compressed floating point value (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        On read, the decoded value lies in [min, min + delta], where delta is max - min rounded to float32, so it can exceed max; it is never clamped to max.
        @param value The float value to serialize.
     */

    #define serialize_compressed_float(stream, value, min, max, res)                                \
    do                                                                                              \
    {                                                                                               \
        if ( !serialize::serialize_compressed_float_internal( stream, value, serialize::converted<float>( min ), serialize::converted<float>( max ), serialize::converted<float>( res ) ) ) \
        {                                                                                           \
            return false;                                                                           \
        }                                                                                           \
    } while (0)

    /**
        Serialize compressed floating point value from precomputed wire constants (read/write/measure).
        The precomputed companion to serialize_compressed_float, designed for generated code: a schema compiler derives max_integer_value, bits and delta from the declaration at code generation time with the same arithmetic as serialize::serialize_compressed_float_params and passes them as literals, so the per-field derivation (a divide, a clamp, a ceil and a bits_required) is never paid at runtime. Wire bytes are identical to serialize_compressed_float by construction.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The float value to serialize.
        @param max_integer_value The quantization step count, exactly as serialize::serialize_compressed_float_params derives it from the declaration.
        @param bits The wire width in bits: serialize::bits_required( 0, max_integer_value ).
        @param delta The range width max - min, in float32.
        @param min The minimum float value of the range.
     */

    #define serialize_compressed_float_precomputed( stream, value, max_integer_value, bits, delta, min )            \
    do                                                                                                              \
    {                                                                                                               \
        if ( !serialize::serialize_compressed_float_precomputed_internal( stream, value, max_integer_value, bits, delta, min ) ) \
        {                                                                                                           \
            return false;                                                                                           \
        }                                                                                                           \
    } while (0)

    template <typename Stream> SERIALIZE_ALWAYS_INLINE bool serialize_double_internal( Stream & stream, double & value )
    {
        uint64_t int_value = 0;
        if ( Stream::IsWriting )
        {
            memcpy( reinterpret_cast<char*>( &int_value ), &value, 8 );
            // STANDARD.md, "double": finite values only, asserted on write like an out of range int
            serialize_assert( double_bits_are_finite( int_value ) );
        }
        serialize_bits( stream, int_value, 64 );
        if ( Stream::IsReading )
        {
            // the read side finite rule at this width, and the only place it lives. See serialize_float_internal
            if ( !double_bits_are_finite( int_value ) )
            {
                return serialize_fail( stream, REFUSAL_NON_FINITE_FLOAT );
            }
            memcpy( reinterpret_cast<char*>( &value ), &int_value, 8 );
        }
        return true;
    }

    /**
        Serialize double precision floating point value to the stream (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The double precision floating point value to serialize.
     */

    #define serialize_double( stream, value )                                       \
        do                                                                          \
        {                                                                           \
            if ( !serialize::serialize_double_internal( stream, value ) )           \
            {                                                                       \
                return false;                                                       \
            }                                                                       \
        } while (0)
#endif // !SERIALIZE_NO_FLOAT

    template <typename Stream> SERIALIZE_ALWAYS_INLINE bool serialize_bytes_internal( Stream & stream, uint8_t * data, int64_t bytes )
    {
        return stream.SerializeBytes( data, bytes );
    }

    /**
        Serialize unsigned 8 bit integer (read/write/measure).
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The unsigned 8 bit integer value.
     */

    #define serialize_uint8( stream, value ) serialize_bits( stream, value, 8 )

    /**
        Serialize unsigned 16 bit integer (read/write/measure).
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The unsigned 16 bit integer value.
     */

    #define serialize_uint16( stream, value ) serialize_bits( stream, value, 16 )

    /**
        Serialize unsigned 32 bit integer (read/write/measure).
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The unsigned 32 bit integer value.
     */

    #define serialize_uint32( stream, value ) serialize_bits( stream, value, 32 )

    /**
        Serialize unsigned 64 bit integer (read/write/measure).
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The unsigned 64 bit integer value.
     */

    #define serialize_uint64( stream, value ) serialize_bits( stream, value, 64 )

    /**
        Serialize a 128 bit unsigned integer (read/write/measure), templated over the 128 bit type.
        The wire format is 128 bits raw: the low 64 bit half first, then the high half, following the lo-then-hi convention of serialize_bits.
        UInt128 may be the native unsigned __int128 (see serialize::uint128_t) or an emulated 128 bit unsigned integer type on compilers without native support, such as pure MSVC.
        The requirements on UInt128 are exactly: construction from uint64_t, operator\<\< and operator\>\> with int shift counts, operator|, and explicit conversion (static_cast) to uint64_t truncating to the low 64 bits.
        This function is a template and only compiles when instantiated, so it is available on every compiler; only the serialize::uint128_t convenience typedef needs the __SIZEOF_INT128__ guard.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The 128 bit unsigned integer value.
        @returns True if the serialize succeeded, false otherwise.
     */

    template <typename Stream, typename UInt128> bool serialize_uint128_internal( Stream & stream, UInt128 & value )
    {
        // refuse narrower types at compile time: a uint64_t here would shift by 64 — undefined
        // behavior — and silently is not the 128 bit operation the caller asked for
        serialize_static_assert( sizeof( UInt128 ) == 16, "serialize_uint128 requires a 128 bit type (did you mean serialize_uint64?)" );

        uint64_t low_half = 0;
        uint64_t high_half = 0;
        if ( Stream::IsWriting )
        {
            low_half = uint64_t( value );
            high_half = uint64_t( value >> 64 );
        }
        serialize_bits( stream, low_half, 64 );
        serialize_bits( stream, high_half, 64 );
        if ( Stream::IsReading )
        {
            value = ( UInt128( high_half ) << 64 ) | UInt128( low_half );
        }
        return true;
    }

    /**
        Serialize unsigned 128 bit integer (read/write/measure).
        The wire format is 128 bits raw: the low 64 bit half first, then the high half, following the lo-then-hi convention of serialize_bits.
        The value may be serialize::uint128_t — which exists on every platform: native unsigned __int128 where the compiler provides it, the emulated serialize_uint128_t elsewhere — or any 128 bit unsigned integer type meeting the requirements documented on serialize_uint128_internal. All representations produce identical bytes.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The 128 bit unsigned integer value.
     */

    #define serialize_uint128( stream, value )                                      \
        do                                                                          \
        {                                                                           \
            if ( !serialize::serialize_uint128_internal( stream, value ) )          \
            {                                                                       \
                return false;                                                       \
            }                                                                       \
        } while (0)

    /**
        Serialize an array of bytes to the stream (read/write/measure).
        This is a helper macro to make unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param data Pointer to the data to be serialized.
        @param bytes The number of bytes to serialize.
     */

    #define serialize_bytes( stream, data, bytes )                                  \
        do                                                                          \
        {                                                                           \
            if ( !serialize::serialize_bytes_internal( stream, data, bytes ) )      \
            {                                                                       \
                return false;                                                       \
            }                                                                       \
        } while (0)

    /*
        UTF-8 well-formedness, one validator with two callers (STANDARD.md, adopted
        2026-08-15): the WRITE path's contract check — a debug-only assert per the
        writes-trusted doctrine, compiled out under NDEBUG — and the READ path's
        refusal rule ("Readers must refuse malformed string payloads"), which binds
        in every build mode, because the read side faces untrusted data. Rejects
        overlong encodings, surrogate code points, values above U+10FFFF, truncated
        sequences and stray continuation bytes. NUL bytes are VALID UTF-8: the
        interior-NUL refusal is a separate rule with its own reason.
    */

    inline bool serialize_string_is_valid_utf8( const char * string, int length )
    {
        int i = 0;
        while ( i < length )
        {
            const uint32_t lead = static_cast<uint8_t>( string[i] );
            if ( lead < 0x80 )
            {
                i += 1;
            }
            else if ( ( lead & 0xE0 ) == 0xC0 )
            {
                if ( lead < 0xC2 )                                                              // overlong
                    return false;
                if ( i + 1 >= length )
                    return false;
                if ( ( static_cast<uint8_t>( string[i+1] ) & 0xC0 ) != 0x80 )
                    return false;
                i += 2;
            }
            else if ( ( lead & 0xF0 ) == 0xE0 )
            {
                if ( i + 2 >= length )
                    return false;
                const uint32_t byte1 = static_cast<uint8_t>( string[i+1] );
                const uint32_t byte2 = static_cast<uint8_t>( string[i+2] );
                if ( ( byte1 & 0xC0 ) != 0x80 || ( byte2 & 0xC0 ) != 0x80 )
                    return false;
                if ( lead == 0xE0 && byte1 < 0xA0 )                                             // overlong
                    return false;
                if ( lead == 0xED && byte1 >= 0xA0 )                                            // surrogate code point
                    return false;
                i += 3;
            }
            else if ( ( lead & 0xF8 ) == 0xF0 )
            {
                if ( lead > 0xF4 )                                                              // above U+10FFFF
                    return false;
                if ( i + 3 >= length )
                    return false;
                const uint32_t byte1 = static_cast<uint8_t>( string[i+1] );
                const uint32_t byte2 = static_cast<uint8_t>( string[i+2] );
                const uint32_t byte3 = static_cast<uint8_t>( string[i+3] );
                if ( ( byte1 & 0xC0 ) != 0x80 || ( byte2 & 0xC0 ) != 0x80 || ( byte3 & 0xC0 ) != 0x80 )
                    return false;
                if ( lead == 0xF0 && byte1 < 0x90 )                                             // overlong
                    return false;
                if ( lead == 0xF4 && byte1 >= 0x90 )                                            // above U+10FFFF
                    return false;
                i += 4;
            }
            else
            {
                return false;                                                                   // continuation or invalid lead byte
            }
        }
        return true;
    }

    template <typename Stream> bool serialize_string_internal( Stream & stream, char * string, int buffer_size )
    {
        int length = 0;
        if ( Stream::IsReading && buffer_size < 1 )
        {
            // IMPLEMENTING.md U7: a reader never traps. A buffer that cannot hold even the
            // terminator is caller misuse on read, and it refuses as value_out_of_range rather
            // than reaching the length field's min <= max assertion. Through serialize_fail, so
            // a stream that already failed keeps its first reason.
            return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
        }
        if ( Stream::IsWriting )
        {
            // the length assertion runs on the size_t strlen returns, before it narrows to int:
            // an assertion placed after the narrowing sees a length already truncated, and a
            // string of 2^32 + 5 bytes truncates to 5, which fits any buffer
            const size_t string_length = strlen( string );
            serialize_assert( buffer_size > 0 );
            serialize_assert( string_length < static_cast<size_t>( buffer_size ) );
            length = static_cast<int>( string_length );
            // the writer's contract, debug only. See serialize_string_is_valid_utf8.
            serialize_assert( serialize_string_is_valid_utf8( string, length ) );
            // IMPLEMENTING.md U10: room for the whole operation, length, align and payload,
            // before any of it is written, so the assertion that fires names the string
            // rather than whichever piece of it ran out first
            serialize_assert( serialize_write_has_room( stream, bits_required( 0, uint32_t( buffer_size - 1 ) ), length ) );
        }
        serialize_int( stream, length, 0, buffer_size - 1 );
        serialize_bytes( stream, reinterpret_cast<uint8_t*>( string ), length );
        if ( Stream::IsReading )
        {
            string[length] = '\0';
            // STANDARD.md, "Readers must refuse malformed string payloads" (adopted
            // 2026-08-15). Interior NUL first: a conforming writer derives the length
            // from strlen, so a zero byte among the transmitted bytes only arrives
            // doctored — and it gives the payload TWO lengths, the wire length and the
            // strlen every consumer downstream computes, with everything between them
            // riding invisibly past whichever side uses the other. NUL is valid UTF-8,
            // so the validator below cannot catch it.
            for ( int i = 0; i < length; i++ )
            {
                if ( string[i] == '\0' )
                {
                    return serialize_fail( stream, REFUSAL_EMBEDDED_NUL );
                }
            }
            if ( !serialize_string_is_valid_utf8( string, length ) )
            {
                return serialize_fail( stream, REFUSAL_INVALID_UTF8 );
            }
        }
        return true;
    }

    /**
        Serialize a string to the stream (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        On read, malformed payloads are refused (STANDARD.md, adopted 2026-08-15): invalid UTF-8 fails the read, and so does an interior NUL byte among the transmitted bytes.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param string The string to serialize write/measure. Pointer to buffer to be filled on read.
        @param buffer_size The size of the string buffer. String with terminating null character must fit into this buffer.
     */

    #define serialize_string( stream, string, buffer_size )                                 \
        do                                                                                  \
        {                                                                                   \
            if ( !serialize::serialize_string_internal( stream, string, buffer_size ) )     \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
        } while (0)


    /**
        Serialize an alignment to the stream (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
     */

    #define serialize_align( stream )                                                       \
        do                                                                                  \
        {                                                                                   \
            if ( !stream.SerializeAlign() )                                                 \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
        } while (0)

    /**
        Serialize the end of the object (read/write/measure).
        Call this after the last field of the top level object, and only there. On read it refuses a stream that does not end exactly where the object does: a whole byte left over fails with trailing_data, and non-zero unused bits in the final byte fail with nonzero_padding. A conforming writer never produces either, so with this in place the same value always reads from exactly one byte sequence. On write and measure it does nothing.
        The read stream must be initialized with exactly the packet's bytes, the count the writer reported with GetBytesProcessed: a reader handed a larger buffer than the packet refuses it here.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
     */

    #define serialize_end( stream )                                                         \
        do                                                                                  \
        {                                                                                   \
            if ( !stream.SerializeEnd() )                                                   \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
        } while (0)

    /**
        Serialize an object to the stream (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param object The object to serialize. Must have a serialize method on it.
     */

    #define serialize_object( stream, object )                                              \
        do                                                                                  \
        {                                                                                   \
            if ( serialize::serialize_stream_failed( stream ) )                             \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
            if ( !( object ).Serialize( stream ) || serialize::serialize_stream_failed( stream ) ) \
            {                                                                               \
                return serialize::serialize_latch_failure( stream );                        \
            }                                                                               \
        }                                                                                   \
        while(0)

    /**
        Refuse the value being read (read).
        The caller's own refusal: the bytes were well formed, every primitive accepted them, and the serialize function's own validation says no, for example an enum value the game does not know or two fields that contradict each other. The stream fails with REFUSAL_REJECTED and the serialize function returns false.
        STANDARD.md, "Refusal reasons", the rejected rule. Rejection is terminal like every other refusal: the stream is poisoned and every later read refuses. The first reason wins: on a stream that already refused, rejecting changes nothing and the latched reason is kept.
        A nested object whose Serialize simply returns false gets the same reason from serialize_object, so `return false;` and serialize_reject agree. serialize_reject is the spelling to prefer at the top level, where no serialize_object wraps the call.
        Rejecting only means something on read. On a write or measure stream it is caller error, debug asserted like any other write side misuse; in release it returns false.
        The latch is modelled in tla/ReadStreamLatch.tla.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. Must be a read stream.
     */

    #define serialize_reject( stream )                                                      \
        do                                                                                  \
        {                                                                                   \
            serialize_assert( Stream::IsReading );                                          \
            return serialize::serialize_fail( stream, serialize::REFUSAL_REJECTED );        \
        }                                                                                   \
        while(0)

    /**
        The int_relative domain: 0 to 2^31 - 1 inclusive.
        Both previous and current lie in it. The domain is a property of the operation, not of the caller's storage type: a 64 bit or unsigned previous of 2^31 is caller error everywhere, exactly as a negative one is.
     */

    const int64_t serialize_int_relative_max = 2147483647;

    /**
        Is a value inside the int_relative domain?
        This is the write side domain check for serialize_int_relative and write_int_relative, and it runs on the caller's value before the macro narrows it to int. An assertion placed after the narrowing sees a value already truncated to int, so it cannot report the out of domain input it exists to diagnose: writing 2^32 + 5 arrives at serialize::serialize_int_relative_internal as 5, in the domain by construction.
        The value is widened rather than narrowed, so an input above the top of the domain fails wherever it came from. An unsigned 64 bit value above 2^63 - 1 widens to a negative int64_t and fails too, which is the right answer: it is above the domain, not below it.
        @param value The caller's value.
        @returns True if the value is in [0,2^31-1].
     */

    template <typename T> inline bool value_in_int_relative_domain( T value )
    {
        const int64_t widened = int64_t( value );
        return widened >= 0 && widened <= serialize_int_relative_max;
    }

    /**
        Accept a reconstructed int_relative value, or refuse the read.
        Every tier reconstructs current in a width that cannot wrap and lands here, where the result is checked against the domain, against previous, and against the destination type. The destination check catches a T narrower than the reconstructed value, which would otherwise be accepted and then narrow to a value at or below previous. current is written only once all checks pass, so a refused read leaves the caller's value exactly as it was, and the refusal fails the stream.
        @param stream The stream the value was read from.
        @param previous The previous value, in the domain.
        @param current The destination. Written only on success.
        @param reconstructed The reconstructed current, computed in a width wide enough that it cannot wrap.
        @returns True if the reconstruction is in the domain, strictly greater than previous, and representable in T, false otherwise.
     */

    template <typename Stream, typename T> SERIALIZE_ALWAYS_INLINE bool serialize_int_relative_accept( Stream & stream, T previous, T & current, int64_t reconstructed )
    {
        if ( reconstructed < 0 || reconstructed > serialize_int_relative_max || reconstructed <= int64_t( previous ) || int64_t( T( reconstructed ) ) != reconstructed )
        {
            return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
        }
        current = T( reconstructed );
        return true;
    }

    /**
        Serialize an integer relative to a previous one (read/write/measure).
        The encoding is a ladder of one-bit flags, each answering "does the difference fit in this tier?": a difference of 1 costs a single bit, then five bounded tiers of 2, 4, 8, 12 and 16 payload bits, then an absolute tier that transmits current itself as 32 raw bits.
        The sequence is strictly increasing and no wrap semantics exist: a caller with a wrapping counter unwraps it before serializing. The domain is 0 to 2^31 - 1 inclusive for both previous and current — previous is the caller's own state and never arrives off the wire, so a previous outside the domain is caller error and is asserted in checked builds.
        On read, every tier's reconstruction is checked: current is reconstructed in a width that cannot wrap, then compared against the domain and against previous, and the read is refused unless it lies in the domain and is strictly greater than previous. The absolute tier's 32 raw bits are read unsigned, so a value with the top bit set is outside the domain and is refused there. A refused read writes nothing to current and fails the stream.
        @param stream The stream object. May be a read, write or measure stream.
        @param previous The previous integer value, in [0,2^31-1].
        @param current The current integer value, in [0,2^31-1] and strictly greater than previous.
        @returns True if the serialize succeeded, false if the read was refused.
     */

    template <typename Stream, typename T> bool serialize_int_relative_internal( Stream & stream, T previous, T & current )
    {
        // previous is the caller's own state and never arrives off the wire, so one outside the domain is caller error:
        // debug asserted on write and measure, and on read a bad declaration refused as value_out_of_range before any
        // bits move (IMPLEMENTING.md U7, U16). Judged on the caller's value as passed, before anything narrows it
        serialize_assert( Stream::IsReading || value_in_int_relative_domain( previous ) );
        if ( Stream::IsReading && !value_in_int_relative_domain( previous ) )
        {
            return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
        }

        uint32_t difference = 0;
        if ( Stream::IsWriting )
        {
            serialize_assert( previous < current );
            serialize_assert( int64_t( current ) <= serialize_int_relative_max );
            difference = uint32_t( current ) - uint32_t( previous );
        }

        bool oneBit = false;
        if ( Stream::IsWriting )
        {
            oneBit = difference == 1;
        }
        serialize_bool( stream, oneBit );
        if ( oneBit )
        {
            if ( Stream::IsReading )
            {
                return serialize_int_relative_accept( stream, previous, current, int64_t( previous ) + 1 );
            }
            return true;
        }

        bool twoBits = false;
        if ( Stream::IsWriting )
        {
            twoBits = difference <= 5;
        }
        serialize_bool( stream, twoBits );
        if ( twoBits )
        {
            serialize_int( stream, difference, 2, 5 );
            if ( Stream::IsReading )
            {
                return serialize_int_relative_accept( stream, previous, current, int64_t( previous ) + int64_t( difference ) );
            }
            return true;
        }

        bool fourBits = false;
        if ( Stream::IsWriting )
        {
            fourBits = difference <= 21;
        }
        serialize_bool( stream, fourBits );
        if ( fourBits )
        {
            serialize_int( stream, difference, 6, 21 );
            if ( Stream::IsReading )
            {
                return serialize_int_relative_accept( stream, previous, current, int64_t( previous ) + int64_t( difference ) );
            }
            return true;
        }

        bool eightBits = false;
        if ( Stream::IsWriting )
        {
            eightBits = difference <= 277;
        }
        serialize_bool( stream, eightBits );
        if ( eightBits )
        {
            serialize_int( stream, difference, 22, 277 );
            if ( Stream::IsReading )
            {
                return serialize_int_relative_accept( stream, previous, current, int64_t( previous ) + int64_t( difference ) );
            }
            return true;
        }

        bool twelveBits = false;
        if ( Stream::IsWriting )
        {
            twelveBits = difference <= 4373;
        }
        serialize_bool( stream, twelveBits );
        if ( twelveBits )
        {
            serialize_int( stream, difference, 278, 4373 );
            if ( Stream::IsReading )
            {
                return serialize_int_relative_accept( stream, previous, current, int64_t( previous ) + int64_t( difference ) );
            }
            return true;
        }

        bool sixteenBits = false;
        if ( Stream::IsWriting )
        {
            sixteenBits = difference <= 69909;
        }
        serialize_bool( stream, sixteenBits );
        if ( sixteenBits )
        {
            serialize_int( stream, difference, 4374, 69909 );
            if ( Stream::IsReading )
            {
                return serialize_int_relative_accept( stream, previous, current, int64_t( previous ) + int64_t( difference ) );
            }
            return true;
        }

        // the absolute tier transmits current, not the difference, as 32 raw bits. the group is
        // UNSIGNED, so a value with the top bit set is outside the domain and is refused below
        // rather than read as a negative sequence number
        uint32_t value = 0;
        if ( Stream::IsWriting )
        {
            value = uint32_t( current );
        }
        serialize_bits( stream, value, 32 );
        if ( Stream::IsReading )
        {
            // STANDARD.md, "int_relative": the writer takes the first tier the difference fits, so
            // the absolute tier only ever carries a difference above the last bounded tier. One
            // that would have fit a bounded tier is a second encoding of the same value, refused
            // as non_canonical. The domain and ordering rule is checked first, so a value outside
            // the domain is refused for that whatever its difference. The bounded tiers need no
            // such check: each one's payload range starts one past the tier above it
            const int64_t reconstructed = int64_t( value );
            if ( reconstructed >= 0 && reconstructed <= serialize_int_relative_max && reconstructed > int64_t( previous ) && reconstructed - int64_t( previous ) <= 69909 )
            {
                return serialize_fail( stream, REFUSAL_NON_CANONICAL );
            }
            return serialize_int_relative_accept( stream, previous, current, reconstructed );
        }

        return true;
    }

    /**
        Serialize an integer value relative to another (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param previous The previous integer value.
        @param current The current integer value.
     */

    #define serialize_int_relative( stream, previous, current )                             \
        do                                                                                  \
        {                                                                                   \
            if ( !serialize::serialize_int_relative_internal( stream, previous, current ) ) \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
        } while (0)

    /**
        Compile time trait marking the integer types usable as fixed point storage.
        Written locally because std::is_integral is not guaranteed to cover __int128 on every compiler, and this header does not include \<type_traits\>.
     */

    template <typename T> struct FixedPointInteger                  { enum { is_integer = 0, is_signed = 0 }; };
    template <> struct FixedPointInteger<signed char>               { enum { is_integer = 1, is_signed = 1 }; };
    template <> struct FixedPointInteger<unsigned char>             { enum { is_integer = 1, is_signed = 0 }; };
    template <> struct FixedPointInteger<short>                     { enum { is_integer = 1, is_signed = 1 }; };
    template <> struct FixedPointInteger<unsigned short>            { enum { is_integer = 1, is_signed = 0 }; };
    template <> struct FixedPointInteger<int>                       { enum { is_integer = 1, is_signed = 1 }; };
    template <> struct FixedPointInteger<unsigned int>              { enum { is_integer = 1, is_signed = 0 }; };
    template <> struct FixedPointInteger<long>                      { enum { is_integer = 1, is_signed = 1 }; };
    template <> struct FixedPointInteger<unsigned long>             { enum { is_integer = 1, is_signed = 0 }; };
    template <> struct FixedPointInteger<long long>                 { enum { is_integer = 1, is_signed = 1 }; };
    template <> struct FixedPointInteger<unsigned long long>        { enum { is_integer = 1, is_signed = 0 }; };
#if defined(__SIZEOF_INT128__)
    template <> struct FixedPointInteger<int128_t>                  { enum { is_integer = 1, is_signed = 1 }; };
    template <> struct FixedPointInteger<uint128_t>                 { enum { is_integer = 1, is_signed = 0 }; };
#endif // #if defined(__SIZEOF_INT128__)
#if defined(SERIALIZE_UINT128_DEFINED)
    // the emulated pair works as storage too. without native __int128 these ARE the serialize
    // typedefs; with it they are a distinct set of types (present when tests are enabled, or
    // when a sibling header defined the block first), so the specializations never collide
    template <> struct FixedPointInteger< ::serialize_int128_t >            { enum { is_integer = 1, is_signed = 1 }; };
    template <> struct FixedPointInteger< ::serialize_uint128_t >           { enum { is_integer = 1, is_signed = 0 }; };
#endif // #if defined(SERIALIZE_UINT128_DEFINED)

    /**
        Compile time map from a 128 bit fixed point storage type to its unsigned counterpart,
        in which the wide codec runs its raw offset math. Both the native and the emulated types
        map to their unsigned partner; two's complement wrap around is exact in both, so the
        codec is representation generic and wide fixed point works on compilers without native
        __int128.
     */

    template <typename T> struct FixedPointUnsigned;

#if defined(__SIZEOF_INT128__)
    template <> struct FixedPointUnsigned<int128_t>                 { typedef uint128_t type; };
    template <> struct FixedPointUnsigned<uint128_t>                { typedef uint128_t type; };
#endif // #if defined(__SIZEOF_INT128__)
#if defined(SERIALIZE_UINT128_DEFINED)
    template <> struct FixedPointUnsigned< ::serialize_int128_t >           { typedef ::serialize_uint128_t type; };
    template <> struct FixedPointUnsigned< ::serialize_uint128_t >          { typedef ::serialize_uint128_t type; };
#endif // #if defined(SERIALIZE_UINT128_DEFINED)

    /**
        Fixed point codec, specialized on storage width.
        The false specialization covers storage of 64 bits or fewer and works entirely in the 64 bit unsigned domain.
        The true specialization covers 128 bit storage. It is representation generic — the raw offset math runs in the storage type's unsigned counterpart via FixedPointUnsigned, and its compile time constants live in the 64 bit domain — so it works with native __int128 storage and with the emulated pair alike, and wide fixed point is available on every platform.
        Splitting on width keeps every shift and every compile time bit count valid for the domain it runs in.
        IMPORTANT: Generally, you don't use this directly. Use the serialize_fixed, read_fixed and write_fixed macros instead.
     */

    template <bool WideStorage> struct FixedPointSerializer;

    template <> struct FixedPointSerializer<false>
    {
        template <int IntegerBits, int FractionalBits, int64_t MinUnits, int64_t MaxUnits, typename Stream, typename Storage>
        static bool Serialize( Stream & stream, Storage & value )
        {
            // the whole unit capacity of the Q format. computed in the unsigned domain so the widest formats (Q64.0 and friends) cannot overflow signed arithmetic
            const int64_t min_representable_units = FixedPointInteger<Storage>::is_signed ?
                int64_t( uint64_t(0) - ( uint64_t(1) << ( IntegerBits - 1 ) ) ) : int64_t(0);
            const int64_t max_representable_units = FixedPointInteger<Storage>::is_signed ?
                int64_t( ( uint64_t(1) << ( IntegerBits - 1 ) ) - 1 ) :
                ( ( IntegerBits >= 64 ) ? INT64_MAX : int64_t( ( uint64_t(1) << ( IntegerBits < 64 ? IntegerBits : 0 ) ) - 1 ) );

            serialize_static_assert( MinUnits >= min_representable_units, "serialize_fixed min bound in whole units does not fit the Q format" );
            serialize_static_assert( MaxUnits <= max_representable_units, "serialize_fixed max bound in whole units does not fit the Q format" );

            // shift the whole unit bounds into raw fixed point units in the unsigned domain, so negative bounds wrap two's complement instead of invoking undefined behavior.
            // everything below is a compile time constant: the bounds, the range and the bit count all fold, so the call site carries no runtime bit width computation at all.
            const uint64_t raw_min = uint64_t( MinUnits ) << FractionalBits;
            const uint64_t raw_max = uint64_t( MaxUnits ) << FractionalBits;
            const uint64_t raw_range = raw_max - raw_min;

            if ( MinUnits == MaxUnits )
            {
                // degenerate range: the value IS the range, nothing to send (STANDARD.md: min == max costs zero bits, on every storage width).
                // the zero bit field still goes through the stream, as a degenerate ranged integer, because every read consults the failure state before it does anything else: a fixed point field on a stream that has already failed must refuse, exactly as a degenerate serialize_int does. On write and on measure this costs nothing and emits nothing
                int32_t degenerate = 0;
                if ( !stream.SerializeInteger( degenerate, 0, 0 ) )
                {
                    return false;
                }
                if ( Stream::IsWriting )
                {
                    serialize_assert( uint64_t( value ) == raw_min );       // all checking is performed by debug asserts on write
                }
                if ( Stream::IsReading )
                {
                    value = Storage( raw_min );
                }
                return true;
            }

            const int bits = BitsRequired64<raw_min, raw_max>::result;

            uint64_t offset = 0;

            if ( Stream::IsWriting )
            {
                // subtract in the unsigned domain: raw - raw_min overflows signed arithmetic when the range is wider than 2^63
                offset = uint64_t( value ) - raw_min;
                serialize_assert( offset <= raw_range );        // the value must be within [min,max] whole units. all checking is performed by debug asserts on write
            }

            if ( bits <= 32 )
            {
                uint32_t unsigned_value = uint32_t( offset );
                if ( !stream.SerializeBits( unsigned_value, bits ) )
                {
                    return false;
                }
                offset = unsigned_value;
            }
            else
            {
                // low dword first, then the high remainder: same convention as serialize_bits and serialize_int64
                uint32_t low_half = uint32_t( offset & 0xFFFFFFFF );
                uint32_t high_half = uint32_t( offset >> 32 );
                if ( !stream.SerializeBits( low_half, 32 ) )
                {
                    return false;
                }
                if ( !stream.SerializeBits( high_half, bits - 32 ) )
                {
                    return false;
                }
                offset = ( uint64_t( high_half ) << 32 ) | low_half;
            }

            if ( Stream::IsReading )
            {
                // reject raw values outside [raw_min,raw_max] smuggled into the bit headroom. reject, never clamp
                if ( offset > raw_range )
                {
                    return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
                }
                // reconstruct in the unsigned domain, then convert: wraps two's complement for signed storage
                value = Storage( raw_min + offset );
            }

            return true;
        }
    };

    template <> struct FixedPointSerializer<true>
    {
        template <int IntegerBits, int FractionalBits, int64_t MinUnits, int64_t MaxUnits, typename Stream, typename Storage>
        static bool Serialize( Stream & stream, Storage & value )
        {
            // the unsigned counterpart of the storage type: native unsigned __int128 for native
            // storage, the emulated serialize_uint128_t for emulated storage. all raw offset math runs
            // in this type, where wrap around is exact two's complement in both representations,
            // so this codec is representation generic and needs no compiler guard at all.
            typedef typename FixedPointUnsigned<Storage>::type Unsigned;

            // the whole unit capacity of the Q format, in the 64 bit compile time domain: with 65
            // or more integer bits the capacity covers any int64 bound, and below that the
            // capacity math fits 64 bits. the inner clamps keep the unselected ternary arms free
            // of invalid shift counts.
            const int64_t min_representable_units = FixedPointInteger<Storage>::is_signed ?
                ( ( IntegerBits >= 65 ) ? INT64_MIN : int64_t( uint64_t(0) - ( uint64_t(1) << ( ( IntegerBits <= 64 ? IntegerBits : 1 ) - 1 ) ) ) ) : int64_t(0);
            const int64_t max_representable_units = FixedPointInteger<Storage>::is_signed ?
                ( ( IntegerBits >= 64 ) ? INT64_MAX : int64_t( ( uint64_t(1) << ( ( IntegerBits < 64 ? IntegerBits : 1 ) - 1 ) ) - 1 ) ) :
                ( ( IntegerBits >= 64 ) ? INT64_MAX : int64_t( ( uint64_t(1) << ( IntegerBits < 64 ? IntegerBits : 0 ) ) - 1 ) );

            serialize_static_assert( MinUnits >= min_representable_units, "serialize_fixed min bound in whole units does not fit the Q format" );
            serialize_static_assert( MaxUnits <= max_representable_units, "serialize_fixed max bound in whole units does not fit the Q format" );

            // shift the whole unit bounds into raw fixed point units in the unsigned 128 bit domain, so negative bounds wrap two's complement instead of invoking undefined behavior.
            // the storage constructor sign extends the int64 bounds for signed storage. everything below folds: the bounds, the range, the bit count and the group structure.
            const Unsigned raw_min = Unsigned( Storage( MinUnits ) ) << FractionalBits;
            const Unsigned raw_max = Unsigned( Storage( MaxUnits ) ) << FractionalBits;
            const Unsigned raw_range = raw_max - raw_min;

            if ( MinUnits == MaxUnits )
            {
                // degenerate range: the value IS the range, nothing to send. the wide path must agree
                // with the narrow path here — FractionalBits of zeros is NOT a degenerate encoding
                // (STANDARD.md: min == max costs zero bits, on every storage width) — and it must
                // consult the failure state through the stream for the same reason the narrow path does
                int32_t degenerate = 0;
                if ( !stream.SerializeInteger( degenerate, 0, 0 ) )
                {
                    return false;
                }
                if ( Stream::IsWriting )
                {
                    serialize_assert( Unsigned( value ) == raw_min );       // all checking is performed by debug asserts on write
                }
                if ( Stream::IsReading )
                {
                    value = Storage( raw_min );
                }
                return true;
            }

            // the wire cost, computed in the 64 bit compile time domain: the range in whole units
            // is exact in a uint64, and shifting it left by FractionalBits adds exactly
            // FractionalBits to its bit length.
            const int bits = BitsRequired64< uint64_t( MinUnits ), uint64_t( MaxUnits ) >::result + FractionalBits;

            Unsigned offset = 0;

            if ( Stream::IsWriting )
            {
                // subtract in the unsigned domain: raw - raw_min overflows signed arithmetic when the range is wider than 2^127
                offset = Unsigned( value ) - raw_min;
                serialize_assert( offset <= raw_range );        // the value must be within [min,max] whole units. all checking is performed by debug asserts on write
            }

            // the offset is written in 32 bit groups, least significant group first: the same convention as serialize_bits.
            // the group structure is selected at compile time, so each SerializeBits call receives a constant bit count.
            uint32_t group0 = 0;
            uint32_t group1 = 0;
            uint32_t group2 = 0;
            uint32_t group3 = 0;

            if ( Stream::IsWriting )
            {
                group0 = uint32_t( uint64_t( offset )       & 0xFFFFFFFF );
                group1 = uint32_t( uint64_t( offset >> 32 ) & 0xFFFFFFFF );
                group2 = uint32_t( uint64_t( offset >> 64 ) & 0xFFFFFFFF );
                group3 = uint32_t( uint64_t( offset >> 96 ) & 0xFFFFFFFF );
            }

            if ( bits <= 32 )
            {
                if ( !stream.SerializeBits( group0, bits ) )
                {
                    return false;
                }
            }
            else if ( bits <= 64 )
            {
                if ( !stream.SerializeBits( group0, 32 ) )
                {
                    return false;
                }
                if ( !stream.SerializeBits( group1, bits - 32 ) )
                {
                    return false;
                }
            }
            else if ( bits <= 96 )
            {
                if ( !stream.SerializeBits( group0, 32 ) )
                {
                    return false;
                }
                if ( !stream.SerializeBits( group1, 32 ) )
                {
                    return false;
                }
                if ( !stream.SerializeBits( group2, bits - 64 ) )
                {
                    return false;
                }
            }
            else
            {
                if ( !stream.SerializeBits( group0, 32 ) )
                {
                    return false;
                }
                if ( !stream.SerializeBits( group1, 32 ) )
                {
                    return false;
                }
                if ( !stream.SerializeBits( group2, 32 ) )
                {
                    return false;
                }
                if ( !stream.SerializeBits( group3, bits - 96 ) )
                {
                    return false;
                }
            }

            if ( Stream::IsReading )
            {
                offset = ( Unsigned( group3 ) << 96 ) | ( Unsigned( group2 ) << 64 ) | ( Unsigned( group1 ) << 32 ) | Unsigned( group0 );

                // reject raw values outside [raw_min,raw_max] smuggled into the bit headroom. reject, never clamp
                if ( offset > raw_range )
                {
                    return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
                }
                // reconstruct in the unsigned domain, then convert: wraps two's complement for signed storage
                value = Storage( raw_min + offset );
            }

            return true;
        }
    };

    template <int IntegerBits, int FractionalBits, int64_t MinUnits, int64_t MaxUnits, typename Stream, typename Storage>
    bool serialize_fixed_internal( Stream & stream, Storage & value )
    {
        serialize_static_assert( FixedPointInteger<Storage>::is_integer == 1, "serialize_fixed storage must be an integer type" );
        serialize_static_assert( IntegerBits >= 1, "serialize_fixed needs at least one integer bit. the sign bit counts for signed storage" );
        serialize_static_assert( FractionalBits >= 0, "serialize_fixed fractional bits can't be negative" );
        serialize_static_assert( IntegerBits + FractionalBits == 8 * static_cast<int>( sizeof( Storage ) ), "serialize_fixed integer bits plus fractional bits must equal the number of bits in the storage type" );
        serialize_static_assert( MinUnits <= MaxUnits, "serialize_fixed min must not exceed max" );

        return FixedPointSerializer< ( 8 * static_cast<int>( sizeof( Storage ) ) > 64 ) >::template Serialize<IntegerBits, FractionalBits, MinUnits, MaxUnits>( stream, value );
    }

    /**
        Serialize a fixed point value to the stream (read/write/measure).
        This is a helper macro to make writing unified serialize functions easier.
        The Q format and the bounds are compile time constants: integer_bits plus fraction_bits must equal the number of bits in the storage type, with the sign bit counting towards integer_bits for signed storage. For example, Q48.16 in an int64_t is ( 48, 16 ) and Q112.16 in a serialize::int128_t is ( 112, 16 ). Any integer storage type works, including 128 bit storage on every platform: native __int128 where the compiler provides it, the emulated pair where it doesn't.
        The bounds are whole units and must be constant expressions: a runtime bound fails to compile, and bounds that don't fit the Q format fail with a static assert. The value is serialized as an offset from min in the minimal number of bits for the range — a constant of the call site — and the round trip is exact: fixed point values are integers underneath, so unlike compressed floats there is no quantization error and results are identical across platforms.
        A degenerate range where min == max is legal and costs zero bits on every storage width: nothing is written, and the reader recovers the value from the range alone — the raw value min << fraction_bits.
        For storage of 64 bits or fewer the wire format is byte identical to serialize_int64 of the raw value over the raw bounds.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The fixed point value to serialize, in [min,max] whole units. The storage type sets the width of the Q format.
        @param integer_bits The number of integer bits in the Q format, including the sign bit for signed storage. Compile time constant.
        @param fraction_bits The number of fractional bits in the Q format. Compile time constant.
        @param min The minimum value in whole units. Compile time constant.
        @param max The maximum value in whole units. Compile time constant.
     */

    #define serialize_fixed( stream, value, integer_bits, fraction_bits, min, max )                                 \
        do                                                                                                          \
        {                                                                                                           \
            if ( !serialize::serialize_fixed_internal<integer_bits, fraction_bits, min, max>( stream, value ) )     \
            {                                                                                                       \
                return false;                                                                                       \
            }                                                                                                       \
        } while (0)

    // read macros corresponding to each serialize_*. useful when you want separate read and write functions.

    /**
        Read bits from the stream, the read-only companion to serialize_bits.
        On a call that does not refuse, value and bits are each evaluated exactly once, in every build mode, so those arguments may carry a side effect. A refused read does not evaluate value, and leaves it as the caller left it. stream may be evaluated more than once: the path wider than 32 bits names it twice, so pass the stream variable itself.
        @param stream The stream object. Must be a read stream.
        @param value The unsigned integer the read writes.
        @param bits The number of bits to read in [1,64].
     */

    #define read_bits( stream, value, bits )                                                \
        do                                                                                  \
        {                                                                                   \
            /* U7 and U16: a bad bit count refuses on read before any bits move, never */  \
            /* an assertion: a reader never traps */                                        \
            const int serialize_macro_bits_ = serialize::bit_count( bits );                 \
            if ( serialize_macro_bits_ <= 0 )                                               \
            {                                                                               \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                                               \
            if ( serialize_macro_bits_ <= 32 )                                              \
            {                                                                               \
                ::uint32_t serialize_macro_uint32_value_;                                   \
                if ( !stream.SerializeBits( serialize_macro_uint32_value_, serialize_macro_bits_ ) ) \
                {                                                                           \
                    return false;                                                           \
                }                                                                           \
                if ( !serialize_decoded_bits_fit_destination( serialize_macro_uint32_value_, serialize_macro_bits_, value ) )          \
                {                                                                           \
                    return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                }                                                                           \
                value = serialize::decoded( serialize_macro_uint32_value_ );                                 \
            }                                                                               \
            else                                                                            \
            {                                                                               \
                ::uint32_t serialize_macro_lo_ = 0;                                         \
                ::uint32_t serialize_macro_hi_ = 0;                                         \
                if ( !stream.SerializeBits( serialize_macro_lo_, 32 ) )                     \
                {                                                                           \
                    return false;                                                           \
                }                                                                           \
                if ( !stream.SerializeBits( serialize_macro_hi_, serialize_macro_bits_ - 32 ) ) \
                {                                                                           \
                    return false;                                                           \
                }                                                                           \
                {                                                                           \
                    const ::uint64_t serialize_macro_ranged_value_ = ( ::uint64_t(serialize_macro_hi_) << 32 ) | serialize_macro_lo_;  \
                    if ( !serialize_decoded_bits_fit_destination( serialize_macro_ranged_value_, serialize_macro_bits_, value ) ) \
                    {                                                                       \
                        return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                    }                                                                       \
                    value = serialize::decoded( serialize_macro_ranged_value_ );                     \
                }                                                                           \
            }                                                                               \
        } while (0)

    /**
        Read a ranged integer from the stream, the read-only companion to serialize_int.
        On a call that does not refuse, value, min and max are each evaluated exactly once, in every build mode, so those arguments may carry a side effect. A refused read does not evaluate value, and leaves it as the caller left it. stream is evaluated once on the path taken.
        @param stream The stream object. Must be a read stream.
        @param value The integer the read writes. A value that does not fit the destination is refused and the destination is left unchanged.
        @param min The minimum value.
        @param max The maximum value.
     */

    #define read_int( stream, value, min, max )                                             \
        do                                                                                  \
        {                                                                                   \
            const serialize::IntBounds serialize_macro_bounds_ =                            \
                serialize::int32_bounds( (min), (max) );                                    \
            /* U7 and U16: a bad declaration refuses on read, before any bits move */       \
            if ( !serialize_macro_bounds_.fits )                                            \
            {                                                                               \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                                               \
            ::int32_t serialize_macro_int32_value_ = 0;                                     \
            if ( !stream.SerializeInteger( serialize_macro_int32_value_,                    \
                    serialize::converted< ::int32_t>( serialize_macro_bounds_.low ),        \
                    serialize::converted< ::int32_t>( serialize_macro_bounds_.high ) ) )    \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
            if ( !serialize_decoded_fits_destination( serialize_macro_int32_value_, value ) )               \
            {                                                                               \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                                               \
            value = serialize::decoded( serialize_macro_int32_value_ );                                      \
        } while (0)

    /**
        Read a ranged 64 bit integer from the stream, the read-only companion to serialize_int64.
        On a call that does not refuse, value, min and max are each evaluated exactly once, in every build mode, so those arguments may carry a side effect. A refused read does not evaluate value, and leaves it as the caller left it. stream is evaluated once on the path taken.
        @param stream The stream object. Must be a read stream.
        @param value The 64 bit integer the read writes.
        @param min The minimum value.
        @param max The maximum value.
     */

    #define read_int64( stream, value, min, max )                                           \
        do                                                                                  \
        {                                                                                   \
            const serialize::IntBounds serialize_macro_bounds_ =                            \
                serialize::int64_bounds( (min), (max) );                                    \
            /* U16: a bound that does not fit int64 refuses before any bits move */         \
            if ( !serialize_macro_bounds_.fits )                                            \
            {                                                                               \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                                               \
            ::int64_t serialize_macro_int64_value_ = 0;                                     \
            if ( !stream.SerializeInteger64( serialize_macro_int64_value_,                  \
                    serialize_macro_bounds_.low, serialize_macro_bounds_.high ) )           \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
            if ( !serialize_decoded_fits_destination( serialize_macro_int64_value_, value ) )               \
            {                                                                               \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                                               \
            value = serialize::decoded( serialize_macro_int64_value_ );                                      \
        } while (0)

    #define read_int128( stream, value, min, max )                                          \
        do                                                                                  \
        {                                                                                   \
            /* U16: a bound that does not fit int128 refuses before any bits move */     \
            if ( !serialize::int128_bounds_fit( (min), (max) ) )                            \
            {                                                                               \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                                               \
            serialize::int128_t serialize_macro_int128_value_ = 0;                                           \
            if ( !stream.SerializeInteger128( serialize_macro_int128_value_, serialize::int128_t( min ), serialize::int128_t( max ) ) ) \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
            if ( !serialize_decoded_fits_destination( serialize_macro_int128_value_, value ) )              \
            {                                                                               \
                return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
            }                                                                               \
            value = serialize::decoded( serialize_macro_int128_value_ );                                     \
        } while (0)

    #define read_fixed( stream, value, integer_bits, fraction_bits, min, max )                                  \
        do                                                                                                      \
        {                                                                                                       \
            if ( !serialize::serialize_fixed_internal<integer_bits, fraction_bits, min, max>( stream, value ) ) \
            {                                                                                                   \
                return false;                                                                                   \
            }                                                                                                   \
        } while (0)

    #define read_bool( stream, value )      read_bits( stream, value, 1 )
    #define read_uint8( stream, value )     read_bits( stream, value, 8 )
    #define read_uint16( stream, value )    read_bits( stream, value, 16 )
    #define read_uint32( stream, value )    read_bits( stream, value, 32 )
    #define read_uint64( stream, value )    read_bits( stream, value, 64 )

    #define read_uint128( stream, value )                                                   \
        do                                                                                  \
        {                                                                                   \
            if ( !serialize::serialize_uint128_internal( stream, value ) )                  \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
        } while (0)

#if !SERIALIZE_NO_FLOAT
    #define read_float                  serialize_float
    #define read_double                 serialize_double
#endif // !SERIALIZE_NO_FLOAT

    #define read_bytes( stream, data, bytes )                                               \
        do                                                                                  \
        {                                                                                   \
            ::uint8_t * serialize_macro_data_ptr_ = serialize::reinterpreted< ::uint8_t*>( data );                                  \
            if ( !stream.SerializeBytes( serialize_macro_data_ptr_, bytes ) )                                \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
        } while (0)

    #define read_string( stream, string, buffer_size )                                      \
        do                                                                                  \
        {                                                                                   \
            char * serialize_macro_string_ptr_ = serialize::reinterpreted<char*>( string );                                         \
            if ( !serialize::serialize_string_internal( stream, serialize_macro_string_ptr_, buffer_size ) )            \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
        } while (0)


    #define read_align                  serialize_align
    #define read_end                    serialize_end
    #define read_object                 serialize_object
    #define read_int_relative           serialize_int_relative

    // write macros corresponding to each serialize_*. useful when you want separate read and write functions.

    /**
        Write bits to the stream, the write-only companion to serialize_bits.
        Carries the same debug assertions: the width is in [1,64], and the value fits in that many bits, checked on the caller's value before it is narrowed to the group width.
        value and bits are each evaluated exactly once, in every build mode, so those arguments may carry a side effect. stream may be evaluated more than once: the path wider than 32 bits names it twice, so pass the stream variable itself.
        @param stream The stream object. Must be a write stream.
        @param value The unsigned integer value to write. Must be in [0,(1\<\<bits)-1].
        @param bits The number of bits to write in [1,64].
     */

    #define write_bits( stream, value, bits )                                               \
        do                                                                                  \
        {                                                                                   \
            const int serialize_macro_bits_ = serialize::bit_count( bits );                 \
            serialize_assert( serialize_macro_bits_ > 0 );                                  \
            ::uint64_t serialize_macro_uint64_value_ = serialize::converted< ::uint64_t>(   \
                serialize::asserted_fits_in_bits( value, serialize_macro_bits_ ) );         \
            if ( serialize_macro_bits_ <= 32 )                                              \
            {                                                                               \
                ::uint32_t serialize_macro_uint32_value_ = static_cast< ::uint32_t>( serialize_macro_uint64_value_ ); \
                stream.SerializeBits( serialize_macro_uint32_value_, serialize_macro_bits_ ); \
            }                                                                               \
            else                                                                            \
            {                                                                               \
                ::uint32_t serialize_macro_lo_ = ::uint32_t( serialize_macro_uint64_value_ & 0xFFFFFFFF ); \
                ::uint32_t serialize_macro_hi_ = ::uint32_t( serialize_macro_uint64_value_ >> 32 ); \
                stream.SerializeBits( serialize_macro_lo_, 32 );                            \
                stream.SerializeBits( serialize_macro_hi_, serialize_macro_bits_ - 32 );    \
            }                                                                               \
        } while (0)

    /**
        Write a ranged integer to the stream, the write-only companion to serialize_int.
        value, min and max are each evaluated exactly once, in every build mode, so those arguments may carry a side effect. stream is evaluated once.
        @param stream The stream object. Must be a write stream.
        @param value The integer value to write in [min,max].
        @param min The minimum value.
        @param max The maximum value.
     */

    #define write_int( stream, value, min, max )                                            \
        do                                                                                  \
        {                                                                                   \
            const serialize::IntBounds serialize_macro_bounds_ =                            \
                serialize::int32_bounds( (min), (max) );                                    \
            serialize_assert( serialize_macro_bounds_.low <= serialize_macro_bounds_.high ); \
            serialize_assert( serialize_macro_bounds_.fits );                               \
            ::int32_t serialize_macro_int32_value_ = serialize::converted< ::int32_t>(      \
                serialize::asserted_in_int64_range( value,                                  \
                    serialize_macro_bounds_.low, serialize_macro_bounds_.high ) );          \
            stream.SerializeInteger( serialize_macro_int32_value_,                          \
                serialize::converted< ::int32_t>( serialize_macro_bounds_.low ),            \
                serialize::converted< ::int32_t>( serialize_macro_bounds_.high ) );         \
        } while (0)

    /**
        Write a ranged 64 bit integer to the stream, the write-only companion to serialize_int64.
        value, min and max are each evaluated exactly once, in every build mode, so those arguments may carry a side effect. stream is evaluated once.
        @param stream The stream object. Must be a write stream.
        @param value The 64 bit integer value to write in [min,max].
        @param min The minimum value.
        @param max The maximum value.
     */

    #define write_int64( stream, value, min, max )                                          \
        do                                                                                  \
        {                                                                                   \
            const serialize::IntBounds serialize_macro_bounds_ =                            \
                serialize::int64_bounds( (min), (max) );                                    \
            serialize_assert( serialize_macro_bounds_.fits );                               \
            serialize_assert( serialize_macro_bounds_.low <= serialize_macro_bounds_.high ); \
            ::int64_t serialize_macro_int64_value_ = serialize::converted< ::int64_t>(      \
                serialize::asserted_in_int64_range( value,                                  \
                    serialize_macro_bounds_.low, serialize_macro_bounds_.high ) );          \
            stream.SerializeInteger64( serialize_macro_int64_value_,                        \
                serialize_macro_bounds_.low, serialize_macro_bounds_.high );                \
        } while (0)

    #define write_int128( stream, value, min, max )                                         \
        do                                                                                  \
        {                                                                                   \
            serialize_assert( serialize::int128_bounds_fit( (min), (max) ) );               \
            serialize_assert( serialize::int128_t( min ) <= serialize::int128_t( max ) );   \
            serialize_assert( serialize::value_in_int128_range( value, serialize::int128_t( min ), serialize::int128_t( max ) ) ); \
            serialize::int128_t serialize_macro_int128_value_ = serialize::int128_t( value );                \
            stream.SerializeInteger128( serialize_macro_int128_value_, serialize::int128_t( min ), serialize::int128_t( max ) ); \
        } while (0)

    #define write_fixed( stream, value, integer_bits, fraction_bits, min, max )                                 \
        do                                                                                                      \
        {                                                                                                       \
            serialize::serialize_fixed_internal<integer_bits, fraction_bits, min, max>( stream, value );        \
        } while (0)

    #define write_bool( stream, value )         write_bits( stream, value, 1 )
    #define write_uint8( stream, value )        write_bits( stream, value, 8 )
    #define write_uint16( stream, value )       write_bits( stream, value, 16 )
    #define write_uint32( stream, value )       write_bits( stream, value, 32 )
    #define write_uint64( stream, value )       write_bits( stream, value, 64 )

    #define write_uint128( stream, value )                                                  \
        do                                                                                  \
        {                                                                                   \
            serialize::uint128_t serialize_macro_uint128_value_ = serialize::uint128_t( value );                                 \
            serialize::serialize_uint128_internal( stream, serialize_macro_uint128_value_ );                 \
        } while (0)

#if !SERIALIZE_NO_FLOAT
    #define write_float( stream, value )                                                    \
        do                                                                                  \
        {                                                                                   \
            float serialize_macro_float_value_ = serialize::converted<float>( value );                                          \
            ::uint32_t serialize_macro_int_value_;                                                           \
            ::memcpy( reinterpret_cast<char*>( &serialize_macro_int_value_ ), &serialize_macro_float_value_, 4 );                                \
            /* finite only, checked after the narrowing to float: a finite double */        \
            /* above FLT_MAX narrows to an infinity, and that is what would be sent */      \
            serialize_assert( serialize::float_bits_are_finite( serialize_macro_int_value_ ) );              \
            stream.SerializeBits( serialize_macro_int_value_, 32 );                                          \
        } while (0)

    #define write_double( stream, value )                                                   \
        do                                                                                  \
        {                                                                                   \
            double serialize_macro_double_value_ = serialize::converted<double>( value );                                       \
            ::uint64_t serialize_macro_int64_value_;                                                         \
            ::memcpy( reinterpret_cast<char*>( &serialize_macro_int64_value_ ), &serialize_macro_double_value_, 8 );                             \
            serialize_assert( serialize::double_bits_are_finite( serialize_macro_int64_value_ ) );           \
            write_bits( stream, serialize_macro_int64_value_, 64 );                                          \
        } while (0)
#endif // !SERIALIZE_NO_FLOAT

    #define write_bytes( stream, data, bytes )                                              \
        do                                                                                  \
        {                                                                                   \
            const ::uint8_t * serialize_macro_data_ptr_ = serialize::reinterpreted<const ::uint8_t*>( data );                       \
            stream.SerializeBytes( serialize_macro_data_ptr_, bytes );                                       \
        } while (0)

    #define write_string( stream, string, buffer_size )                                     \
        do                                                                                  \
        {                                                                                   \
            /* the length assertion runs on the size_t strlen returns, before it narrows */ \
            /* to int. See serialize::serialize_string_internal */                          \
            const ::size_t serialize_macro_string_length_ = ::strlen( string );                              \
            serialize_assert( (buffer_size) > 0 );                                          \
            serialize_assert( serialize_macro_string_length_ < static_cast< ::size_t>( buffer_size ) );                  \
            int serialize_macro_length_ = static_cast<int>( serialize_macro_string_length_ );                                               \
            /* the writer's contract, debug only. See serialize_string_is_valid_utf8 */     \
            serialize_assert( serialize::serialize_string_is_valid_utf8( string, serialize_macro_length_ ) );\
            write_int( stream, serialize_macro_length_, 0, (buffer_size) - 1 );                              \
            write_bytes( stream, serialize::reinterpreted<const ::uint8_t*>( string ), serialize_macro_length_ );                         \
        } while (0)


    #define write_align( stream )                                                           \
        do                                                                                  \
        {                                                                                   \
            stream.SerializeAlign();                                                        \
        } while (0)

    #define write_end( stream )                                                             \
        do                                                                                  \
        {                                                                                   \
            stream.SerializeEnd();                                                          \
        } while (0)

    #define write_object( stream, object )                                                  \
        do                                                                                  \
        {                                                                                   \
            ( object ).Serialize( stream );                                                 \
        }                                                                                   \
        while(0)

    /**
        Write an integer relative to a previous one, the write-only companion to serialize_int_relative.
        Carries the same debug assertion on the domain, checked on the caller's value before it is narrowed to int: an assertion inside the helper sees a value already truncated, and 2^32 + 5 truncates to 5, which is in the domain.
        @param stream The stream object. Must be a write stream.
        @param previous The previous integer value, in [0,2^31-1].
        @param current The current integer value, in [0,2^31-1] and strictly greater than previous.
     */

    #define write_int_relative( stream, previous, current )                                 \
        do                                                                                  \
        {                                                                                   \
            serialize_assert( serialize::value_in_int_relative_domain( current ) );         \
            int serialize_macro_current_value_ = serialize::converted<int>( current );                                          \
            serialize::serialize_int_relative_internal( stream, previous, serialize_macro_current_value_ );  \
        } while (0)

    // The compile time parameter surface below uses C++14 relaxed constexpr, and consumers vendor
    // this header into pre-C++11 builds (the cxx03-consumer CI leg compiles it at -std=c++03).
    // The surface is additive and aimed at generated code, so language modes older than C++14
    // simply do not get it: everything else in the header stays available. MSVC reports
    // __cplusplus as 199711L unless /Zc:__cplusplus is set, so it is detected by version instead
    // (VS2017, _MSC_VER 1910, carries full C++14 constexpr in every language mode it supports).
#if ( defined( __cplusplus ) && __cplusplus >= 201402L ) || ( defined( _MSC_VER ) && _MSC_VER >= 1910 )
#define SERIALIZE_HAS_COMPILE_TIME_SURFACE 1
#endif

#if defined( SERIALIZE_HAS_COMPILE_TIME_SURFACE )

    // ------------------------------------------------------------------------------------------
    //
    //      Compile time parameter surface (experimental, for generated code)
    //
    //      When serialize calls are generated from a schema, min/max/bits are known at code
    //      generation time. The templates below move them into template argument position, so
    //      the bit count is a compile time constant: no runtime bits_required call, no runtime
    //      min/max parameter plumbing, and the 32/64 bit split resolves on a constant condition.
    //      The wire bytes are identical to the runtime forms given identical inputs, so a code
    //      generator can switch between forms without a wire change.
    //
    //      Humans keep the serialize_* macros above. Generated code calls these templates
    //      directly and emits its own `if ( !... ) return false;`, or uses the thin
    //      serialize_*_compile_time macro wrappers below.
    //
    // ------------------------------------------------------------------------------------------

    /**
        Calculates the number of bits required to serialize an integer in range [min,max], as a constant expression.
        The constexpr companion to serialize::bits_required and serialize::bits_required64, for use in template argument position.
        C++14 relaxed constexpr, matching the oldest standard this header is compiled at in practice (compilers' defaults: this project configures no -std flag).
        @param min The minimum value, converted to the unsigned domain (sign extended for signed ranges).
        @param max The maximum value, converted to the unsigned domain (sign extended for signed ranges).
        @returns The number of bits required to serialize the integer in [0,64].
     */

    constexpr int bits_required64_constexpr( uint64_t min, uint64_t max )
    {
        // subtract in the unsigned domain: max - min overflows signed arithmetic when the range is wider than 2^63.
        // sign extended int32 bounds wrap to the same difference, so this one function covers both integer domains.
        int bits = 0;
        for ( uint64_t diff = max - min; diff != 0; diff >>= 1 )
        {
            bits++;
        }
        return bits;
    }

    /**
        Serialize an integer with compile time bounds (read/write/measure).
        The compile time companion to WriteStream::SerializeInteger and ReadStream::SerializeInteger: the bit count is a constant, so there is no runtime bits_required call and no min/max parameter traffic.
        Wire bytes are identical to the runtime form given identical inputs.
        On write, the value is checked by debug asserts only, matching the runtime form. On read, the value off the wire is validated against the constant bounds and the function returns false on out of range data.
        @tparam Min The minimum value. Must be less than or equal to Max (enforced at compile time).
        @tparam Max The maximum value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The integer value in [Min,Max]. Written on write/measure, filled in on read.
        @returns True if the serialize succeeded, false if the read data is truncated or out of range.
     */

    template <int32_t Min, int32_t Max, typename Stream> bool SerializeIntConst( Stream & stream, int32_t & value )
    {
        static_assert( Min <= Max, "serialize: min must be less than or equal to max" );
        constexpr int bits = bits_required64_constexpr( uint64_t( int64_t( Min ) ), uint64_t( int64_t( Max ) ) );
        if ( bits == 0 )
        {
            // degenerate range: the value IS the range, nothing to send. Through the runtime form so a
            // failed stream still consults its latch and refuses a zero bit read, exactly as it does there.
            return stream.SerializeInteger( value, Min, Max );
        }
        uint32_t unsigned_value = 0;
        if ( Stream::IsWriting )
        {
            serialize_assert( value >= Min );
            serialize_assert( value <= Max );
            // subtract in the unsigned domain: value - min overflows signed arithmetic when the range is wider than 2^31
            unsigned_value = uint32_t( value ) - uint32_t( Min );
        }
        if ( !stream.SerializeBits( unsigned_value, bits ) )
        {
            return false;
        }
        if ( Stream::IsReading )
        {
            if ( unsigned_value > uint32_t( Max ) - uint32_t( Min ) )
            {
                return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
            }
            // add in the unsigned domain: unsigned_value + min overflows signed arithmetic when the range is wider than 2^31
            value = int32_t( unsigned_value + uint32_t( Min ) );
        }
        return true;
    }

    /**
        Serialize a 64 bit integer with compile time bounds (read/write/measure).
        The compile time companion to WriteStream::SerializeInteger64 and ReadStream::SerializeInteger64: the bit count is a constant, and the one dword vs two dword split resolves on a constant condition, so the dead branch folds.
        Wire bytes are identical to the runtime form given identical inputs: low dword first, then the high remainder, same convention as serialize_bits and serialize_uint64.
        On write, the value is checked by debug asserts only, matching the runtime form. On read, the value off the wire is validated against the constant bounds and the function returns false on out of range data.
        @tparam Min The minimum value. Must be less than or equal to Max (enforced at compile time).
        @tparam Max The maximum value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The integer value in [Min,Max]. Written on write/measure, filled in on read.
        @returns True if the serialize succeeded, false if the read data is truncated or out of range.
     */

    template <int64_t Min, int64_t Max, typename Stream> bool SerializeInt64Const( Stream & stream, int64_t & value )
    {
        static_assert( Min <= Max, "serialize: min must be less than or equal to max" );
        constexpr int bits = bits_required64_constexpr( uint64_t( Min ), uint64_t( Max ) );
        if ( bits == 0 )
        {
            // degenerate range: the value IS the range, nothing to send. Through the runtime form so a
            // failed stream still consults its latch and refuses a zero bit read, exactly as it does there.
            return stream.SerializeInteger64( value, Min, Max );
        }
        uint64_t unsigned_value = 0;
        if ( Stream::IsWriting )
        {
            serialize_assert( value >= Min );
            serialize_assert( value <= Max );
            // subtract in the unsigned domain: value - min overflows signed arithmetic when the range is wider than 2^63
            unsigned_value = uint64_t( value ) - uint64_t( Min );
        }
        if ( bits <= 32 )       // constant condition: the dead branch folds at compile time
        {
            uint32_t unsigned_value32 = uint32_t( unsigned_value );
            if ( !stream.SerializeBits( unsigned_value32, bits ) )
            {
                return false;
            }
            if ( Stream::IsReading )
            {
                unsigned_value = unsigned_value32;
            }
        }
        else
        {
            // low dword first, then the high remainder: same convention as serialize_bits and serialize_uint64
            uint32_t lo = uint32_t( unsigned_value & 0xFFFFFFFF );
            uint32_t hi = uint32_t( unsigned_value >> 32 );
            if ( !stream.SerializeBits( lo, 32 ) )
            {
                return false;
            }
            if ( !stream.SerializeBits( hi, bits - 32 ) )
            {
                return false;
            }
            if ( Stream::IsReading )
            {
                unsigned_value = ( uint64_t( hi ) << 32 ) | lo;
            }
        }
        if ( Stream::IsReading )
        {
            if ( unsigned_value > uint64_t( Max ) - uint64_t( Min ) )
            {
                return serialize_fail( stream, REFUSAL_VALUE_OUT_OF_RANGE );
            }
            // add in the unsigned domain: unsigned_value + min overflows signed arithmetic when the range is wider than 2^63
            value = int64_t( unsigned_value + uint64_t( Min ) );
        }
        return true;
    }

    /**
        Serialize a compile time number of bits (read/write/measure).
        The compile time companion to WriteStream::SerializeBits and ReadStream::SerializeBits for widths up to 32: the width is a constant, so there is no runtime bits parameter traffic.
        Wire bytes are identical to the runtime form given identical inputs.
        On write, the value is checked by debug asserts only, matching the runtime form (it must be in [0,(1<<Bits)-1]).
        @tparam Bits The number of bits to serialize, in [1,32] (enforced at compile time).
        @param stream The stream object. May be a read, write or measure stream.
        @param value The unsigned integer value. Written on write/measure, filled in on read.
        @returns True if the serialize succeeded, false if the read data is truncated.
     */

    template <int Bits, typename Stream> bool SerializeBitsConst( Stream & stream, uint32_t & value )
    {
        static_assert( Bits > 0, "serialize: bits must be greater than zero" );
        static_assert( Bits <= 32, "serialize: bits must be less than or equal to 32. use SerializeBits64Const for wider values" );
        return stream.SerializeBits( value, Bits );
    }

    /**
        Serialize a compile time number of bits from a 64 bit value (read/write/measure).
        The compile time companion to the serialize_bits macro for widths up to 64: the width is a constant, and the one dword vs two dword split resolves on a constant condition, so the dead branch folds.
        Wire bytes are identical to the runtime form given identical inputs: low dword first, then the high remainder.
        On write, the value is checked by debug asserts only, matching the runtime form (it must be in [0,(1<<Bits)-1]).
        @tparam Bits The number of bits to serialize, in [1,64] (enforced at compile time).
        @param stream The stream object. May be a read, write or measure stream.
        @param value The unsigned 64 bit integer value. Written on write/measure, filled in on read.
        @returns True if the serialize succeeded, false if the read data is truncated.
     */

    template <int Bits, typename Stream> bool SerializeBits64Const( Stream & stream, uint64_t & value )
    {
        static_assert( Bits > 0, "serialize: bits must be greater than zero" );
        static_assert( Bits <= 64, "serialize: bits must be less than or equal to 64" );
        if ( Bits <= 32 )       // constant condition: the dead branch folds at compile time
        {
            uint32_t value32 = 0;
            if ( !Stream::IsReading )
            {
                value32 = uint32_t( value );
            }
            if ( !stream.SerializeBits( value32, Bits ) )
            {
                return false;
            }
            if ( Stream::IsReading )
            {
                value = value32;
            }
        }
        else
        {
            // low dword first, then the high remainder: same convention as serialize_bits and serialize_uint64
            uint32_t lo = 0;
            uint32_t hi = 0;
            if ( !Stream::IsReading )
            {
                lo = uint32_t( value & 0xFFFFFFFF );
                hi = uint32_t( value >> 32 );
            }
            if ( !stream.SerializeBits( lo, 32 ) )
            {
                return false;
            }
            if ( !stream.SerializeBits( hi, Bits - 32 ) )
            {
                return false;
            }
            if ( Stream::IsReading )
            {
                value = ( uint64_t( hi ) << 32 ) | lo;
            }
        }
        return true;
    }

    /**
        Serialize integer value with compile time bounds (read/write/measure).
        The compile time companion to serialize_int. min and max are expanded into template argument position, so they must be constant expressions: a runtime value fails to compile, deliberately.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The integer value to serialize in [min,max]. On read, a value that does not fit the destination is refused and the destination is left unchanged.
        @param min The minimum value. Must be a constant expression.
        @param max The maximum value. Must be a constant expression.
     */

    #define serialize_int_compile_time( stream, value, min, max )                           \
        do                                                                                  \
        {                                                                                   \
            ::int32_t serialize_macro_int32_value_ = 0;                                                      \
            if ( Stream::IsWriting )                                                        \
            {                                                                               \
                serialize_assert( serialize::value_in_int64_range( value, ::int64_t( min ), ::int64_t( max ) ) ); \
                serialize_macro_int32_value_ = serialize::converted< ::int32_t>( value );                                       \
            }                                                                               \
            if ( !serialize::SerializeIntConst<(min), (max)>( stream, serialize_macro_int32_value_ ) )       \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
            if ( Stream::IsReading )                                                        \
            {                                                                               \
                if ( !serialize_decoded_fits_destination( serialize_macro_int32_value_, value ) ) \
                {                                                                           \
                    return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                }                                                                           \
                value = serialize::decoded( serialize_macro_int32_value_ );                              \
            }                                                                               \
        } while (0)

    /**
        Serialize a 64 bit integer value with compile time bounds (read/write/measure).
        The compile time companion to serialize_int64. min and max are expanded into template argument position, so they must be constant expressions: a runtime value fails to compile, deliberately.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The 64 bit integer value to serialize in [min,max]. On read, a value that does not fit the destination is refused and the destination is left unchanged.
        @param min The minimum value. Must be a constant expression.
        @param max The maximum value. Must be a constant expression.
     */

    #define serialize_int64_compile_time( stream, value, min, max )                         \
        do                                                                                  \
        {                                                                                   \
            ::int64_t serialize_macro_int64_value_ = 0;                                                      \
            if ( Stream::IsWriting )                                                        \
            {                                                                               \
                serialize_assert( serialize::value_in_int64_range( value, ::int64_t( min ), ::int64_t( max ) ) ); \
                serialize_macro_int64_value_ = serialize::converted< ::int64_t>( value );                                       \
            }                                                                               \
            if ( !serialize::SerializeInt64Const<(min), (max)>( stream, serialize_macro_int64_value_ ) )     \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
            if ( Stream::IsReading )                                                        \
            {                                                                               \
                if ( !serialize_decoded_fits_destination( serialize_macro_int64_value_, value ) ) \
                {                                                                           \
                    return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                }                                                                           \
                value = serialize::decoded( serialize_macro_int64_value_ );                              \
            }                                                                               \
        } while (0)

    /**
        Serialize a compile time number of bits to the stream (read/write/measure).
        The compile time companion to serialize_bits for widths up to 32. bits is expanded into template argument position, so it must be a constant expression: a runtime value fails to compile, deliberately.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The unsigned integer value to serialize. On read, the field is a bit pattern, judged as serialize_bits judges it: a field the destination cannot hold is refused and the destination is left unchanged.
        @param bits The number of bits to serialize in [1,32]. Must be a constant expression.
     */

    #define serialize_bits_compile_time( stream, value, bits )                              \
        do                                                                                  \
        {                                                                                   \
            ::uint32_t serialize_macro_uint32_value_ = 0;                                                    \
            if ( Stream::IsWriting )                                                        \
            {                                                                               \
                serialize_assert( serialize::value_fits_in_bits( value, bits ) );           \
                serialize_macro_uint32_value_ = serialize::converted< ::uint32_t>( value );                                     \
            }                                                                               \
            if ( !serialize::SerializeBitsConst<(bits)>( stream, serialize_macro_uint32_value_ ) )           \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
            if ( Stream::IsReading )                                                        \
            {                                                                               \
                if ( !serialize_decoded_bits_fit_destination( serialize_macro_uint32_value_, (bits), value ) ) \
                {                                                                           \
                    return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                }                                                                           \
                value = serialize::decoded( serialize_macro_uint32_value_ );                             \
            }                                                                               \
        } while (0)

    /**
        Serialize a compile time number of bits from a 64 bit value to the stream (read/write/measure).
        The compile time companion to serialize_bits for widths up to 64. bits is expanded into template argument position, so it must be a constant expression: a runtime value fails to compile, deliberately.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The unsigned 64 bit integer value to serialize. On read, the field is a bit pattern, judged as serialize_bits judges it: a field the destination cannot hold is refused and the destination is left unchanged.
        @param bits The number of bits to serialize in [1,64]. Must be a constant expression.
     */

    #define serialize_bits64_compile_time( stream, value, bits )                            \
        do                                                                                  \
        {                                                                                   \
            ::uint64_t serialize_macro_uint64_value_ = 0;                                                    \
            if ( Stream::IsWriting )                                                        \
            {                                                                               \
                serialize_assert( serialize::value_fits_in_bits( value, bits ) );           \
                serialize_macro_uint64_value_ = serialize::converted< ::uint64_t>( value );                                     \
            }                                                                               \
            if ( !serialize::SerializeBits64Const<(bits)>( stream, serialize_macro_uint64_value_ ) )         \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
            if ( Stream::IsReading )                                                        \
            {                                                                               \
                if ( !serialize_decoded_bits_fit_destination( serialize_macro_uint64_value_, (bits), value ) ) \
                {                                                                           \
                    return serialize::serialize_fail( stream, serialize::REFUSAL_VALUE_OUT_OF_RANGE ); \
                }                                                                           \
                value = serialize::decoded( serialize_macro_uint64_value_ );                                                       \
            }                                                                               \
        } while (0)

    /**
        Serialize a boolean value to the stream through the compile time surface (read/write/measure).
        The compile time companion to serialize_bool: one bit, width resolved at compile time.
        Serialize macros returns false on error so we don't need to use exceptions for error handling on read. This is an important safety measure because packet data comes from the network and may be malicious.
        IMPORTANT: This macro must be called inside a templated serialize function with template \<typename Stream\>. The serialize method must have a bool return value.
        @param stream The stream object. May be a read, write or measure stream.
        @param value The boolean value to serialize.
     */

    #define serialize_bool_compile_time( stream, value )                                    \
        do                                                                                  \
        {                                                                                   \
            ::uint32_t serialize_macro_uint32_bool_value_ = 0;                                               \
            if ( Stream::IsWriting )                                                        \
            {                                                                               \
                serialize_macro_uint32_bool_value_ = ( value ) ? 1 : 0;                                      \
            }                                                                               \
            if ( !serialize::SerializeBitsConst<1>( stream, serialize_macro_uint32_bool_value_ ) )           \
            {                                                                               \
                return false;                                                               \
            }                                                                               \
            if ( Stream::IsReading )                                                        \
            {                                                                               \
                value = serialize_macro_uint32_bool_value_ ? true : false;                                   \
            }                                                                               \
        } while (0)

#endif // #if defined( SERIALIZE_HAS_COMPILE_TIME_SURFACE )
}

/**
    Copy a string into a fixed-size char buffer, bounded for serialize_string.
    Copies the longest prefix of source that stops before its first NUL, is at most dest_size - 1 bytes, and does not end inside a UTF-8 sequence: a cut that would leave a lead byte without all of its continuation bytes backs off to the start of that sequence. The rest of dest is zeroed, so the result is NUL terminated. Whenever source is well-formed UTF-8, serialize_string with buffer_size = dest_size accepts the result (IMPLEMENTING.md U15; since 2.1.1, before which the copy cut at a byte and could split a character).
    @param dest The destination buffer, at least dest_size bytes.
    @param source The NUL terminated source string.
    @param dest_size The size of dest in bytes, at least 1 (write misuse otherwise, debug asserted).
 */

inline void serialize_copy_string( char * dest, const char * source, size_t dest_size )
{
    serialize_assert( dest );
    serialize_assert( source );
    serialize_assert( dest_size >= 1 );
    memset( dest, 0, dest_size );
    size_t length = 0;
    while ( length < dest_size - 1 && source[length] != '\0' )
    {
        length++;
    }
    // the cut fell inside a UTF-8 sequence exactly when the first byte left out is a
    // continuation byte (10xxxxxx): back off to the start of that sequence. NUL ends
    // the source and is never a continuation byte, so an uncut copy never backs off
    while ( length > 0 && ( uint8_t( source[length] ) & 0xC0 ) == 0x80 )
    {
        length--;
    }
    memcpy( dest, source, length );
}


#if defined( SERIALIZE_ENABLE_TESTS ) && SERIALIZE_ENABLE_TESTS

#include <stdio.h>      // printf
#include <stdlib.h>     // exit, getenv

/**
    Under a passing test, the test's name prints and nothing else. The suite's
    informational narration -- check counts, negative-control statistics, skip
    reasons, which contraction discipline this build exercised -- is opt-in:
    set SERIALIZE_TEST_VERBOSE=1 in the environment to restore it. Failures
    print everything relevant regardless, and no check runs or does not run
    because of this switch -- it gates narration only.
 */
inline bool serialize_test_verbose()
{
    const char * value = getenv( "SERIALIZE_TEST_VERBOSE" );
    return value != NULL && value[0] != '\0' && !( value[0] == '0' && value[1] == '\0' );
}

inline void SerializeCheckHandler( const char * condition,
                                   const char * function,
                                   const char * file,
                                   int line )
{
    printf( "check failed: ( %s ), function %s, file %s, line %d\n", condition, function, file, line );
    fflush( stdout );       // the trap below skips atexit, so a buffered stdout (any pipe: CI) would lose the line above
#ifndef NDEBUG
    #if defined( __GNUC__ )
        __builtin_trap();
    #elif defined( _MSC_VER )
        __debugbreak();
    #endif
#endif
    exit( 1 );
}

#define serialize_check( condition )                                                    \
do                                                                                      \
{                                                                                       \
    if ( !(condition) )                                                                 \
    {                                                                                   \
        SerializeCheckHandler( #condition, __FUNCTION__, __FILE__, __LINE__ );          \
    }                                                                                   \
} while(0)

inline void test_endian()
{
    uint32_t value = 0x11223344;

    const char * bytes = (const char*) &value;

#if SERIALIZE_LITTLE_ENDIAN

    serialize_check( bytes[0] == 0x44 );
    serialize_check( bytes[1] == 0x33 );
    serialize_check( bytes[2] == 0x22 );
    serialize_check( bytes[3] == 0x11 );

#else // #if SERIALIZE_LITTLE_ENDIAN

    serialize_check( bytes[3] == 0x44 );
    serialize_check( bytes[2] == 0x33 );
    serialize_check( bytes[1] == 0x22 );
    serialize_check( bytes[0] == 0x11 );

#endif // #if SERIALIZE_LITTLE_ENDIAN
}

inline void test_bitpacker()
{
    const int BufferSize = 256;

    uint8_t buffer[BufferSize];

    serialize::BitWriter writer( buffer, BufferSize );

    serialize_check( writer.GetData() == buffer );
    serialize_check( writer.GetBitsWritten() == 0 );
    serialize_check( writer.GetBytesWritten() == 0 );
    serialize_check( writer.GetBitsAvailable() == BufferSize * 8 );

    writer.WriteBits( 0, 1 );
    writer.WriteBits( 1, 1 );
    writer.WriteBits( 10, 8 );
    writer.WriteBits( 255, 8 );
    writer.WriteBits( 1000, 10 );
    writer.WriteBits( 50000, 16 );
    writer.WriteBits( 9999999, 32 );
    writer.FlushBits();

    const int bitsWritten = 1 + 1 + 8 + 8 + 10 + 16 + 32;

    serialize_check( writer.GetBytesWritten() == 10 );
    serialize_check( writer.GetBitsWritten() == bitsWritten );
    serialize_check( writer.GetBitsAvailable() == BufferSize * 8 - bitsWritten );

    const int bytesWritten = (int) writer.GetBytesWritten();

    serialize_check( bytesWritten == 10 );

    memset( buffer + bytesWritten, 0, (size_t) ( BufferSize - bytesWritten ) );

    serialize::BitReader reader( buffer, bytesWritten );

    serialize_check( reader.GetBitsRead() == 0 );
    serialize_check( reader.GetBitsRemaining() == bytesWritten * 8 );

    uint32_t a = reader.ReadBits( 1 );
    uint32_t b = reader.ReadBits( 1 );
    uint32_t c = reader.ReadBits( 8 );
    uint32_t d = reader.ReadBits( 8 );
    uint32_t e = reader.ReadBits( 10 );
    uint32_t f = reader.ReadBits( 16 );
    uint32_t g = reader.ReadBits( 32 );

    serialize_check( a == 0 );
    serialize_check( b == 1 );
    serialize_check( c == 10 );
    serialize_check( d == 255 );
    serialize_check( e == 1000 );
    serialize_check( f == 50000 );
    serialize_check( g == 9999999 );

    serialize_check( reader.GetBitsRead() == bitsWritten );
    serialize_check( reader.GetBitsRemaining() == bytesWritten * 8 - bitsWritten );
}

inline void test_bits_required()
{
    serialize_check( serialize::bits_required( 0, 0 ) == 0 );
    serialize_check( serialize::bits_required( 0, 1 ) == 1 );
    serialize_check( serialize::bits_required( 0, 2 ) == 2 );
    serialize_check( serialize::bits_required( 0, 3 ) == 2 );
    serialize_check( serialize::bits_required( 0, 4 ) == 3 );
    serialize_check( serialize::bits_required( 0, 5 ) == 3 );
    serialize_check( serialize::bits_required( 0, 6 ) == 3 );
    serialize_check( serialize::bits_required( 0, 7 ) == 3 );
    serialize_check( serialize::bits_required( 0, 8 ) == 4 );
    serialize_check( serialize::bits_required( 0, 255 ) == 8 );
    serialize_check( serialize::bits_required( 0, 65535 ) == 16 );
    serialize_check( serialize::bits_required( 0, 4294967295 ) == 32 );
}

template <uint32_t x> inline void check_bit_helpers_compile_time()
{
    serialize_check( static_cast<uint32_t>( serialize::PopCount<x>::result ) == serialize::popcount( x ) );
    serialize_check( static_cast<uint32_t>( serialize::Log2<x>::result ) == serialize::log2( x ) );
}

template <int64_t min, int64_t max> inline void check_bits_required_compile_time()
{
    serialize_check( static_cast<int>( serialize::BitsRequired<min, max>::result ) == serialize::bits_required( static_cast<uint32_t>( min ), static_cast<uint32_t>( max ) ) );
}

inline void test_compile_time_bit_helpers()
{
    // PopCount and Log2 against their runtime forms at the boundary shapes: zero, one, powers of
    // two, one less than a power of two, and the top of the 32 bit range.
    check_bit_helpers_compile_time<0>();
    check_bit_helpers_compile_time<1>();
    check_bit_helpers_compile_time<2>();
    check_bit_helpers_compile_time<3>();
    check_bit_helpers_compile_time<4>();
    check_bit_helpers_compile_time<7>();
    check_bit_helpers_compile_time<8>();
    check_bit_helpers_compile_time<15>();
    check_bit_helpers_compile_time<16>();
    check_bit_helpers_compile_time<31>();
    check_bit_helpers_compile_time<32>();
    check_bit_helpers_compile_time<255>();
    check_bit_helpers_compile_time<256>();
    check_bit_helpers_compile_time<65535>();
    check_bit_helpers_compile_time<65536>();
    check_bit_helpers_compile_time<0x7FFFFFFF>();
    check_bit_helpers_compile_time<0x80000000>();
    check_bit_helpers_compile_time<0xFFFFFFFF>();

    // the full word: 32 bits set, and the highest set bit is 31
    serialize_check( ( serialize::PopCount<0xFFFFFFFF>::result ) == 32 );
    serialize_check( ( serialize::Log2<0xFFFFFFFF>::result ) == 31 );

    // BitsRequired against the runtime bits_required over the same boundaries, plus a signed
    // range and a degenerate range where min == max.
    check_bits_required_compile_time<0, 0>();
    check_bits_required_compile_time<5, 5>();
    check_bits_required_compile_time<0, 1>();
    check_bits_required_compile_time<0, 2>();
    check_bits_required_compile_time<0, 3>();
    check_bits_required_compile_time<0, 4>();
    check_bits_required_compile_time<0, 7>();
    check_bits_required_compile_time<0, 8>();
    check_bits_required_compile_time<0, 15>();
    check_bits_required_compile_time<0, 16>();
    check_bits_required_compile_time<0, 255>();
    check_bits_required_compile_time<0, 256>();
    check_bits_required_compile_time<0, 65535>();
    check_bits_required_compile_time<0, 65536>();
    check_bits_required_compile_time<0, 0x7FFFFFFF>();
    check_bits_required_compile_time<-100, 100>();
    check_bits_required_compile_time<INT32_MIN, INT32_MAX>();
    check_bits_required_compile_time<0, 0xFFFFFFFF>();
}

inline void test_bits_required_metafunctions()
{
    serialize_check( serialize::PopCount<0>::result == 0 );
    serialize_check( serialize::PopCount<1>::result == 1 );
    serialize_check( serialize::PopCount<0xFF>::result == 8 );
    serialize_check( serialize::PopCount<0xF0F0F0F0>::result == 16 );
    serialize_check( serialize::PopCount<0xFFFFFFFF>::result == 32 );
    serialize_check( serialize::PopCount<0xF0F0F0F0F0F0F0F0ULL>::result == 32 );
    serialize_check( serialize::PopCount<0xFFFFFFFFFFFFFFFFULL>::result == 64 );

    serialize_check( serialize::Log2<0>::result == 0 );
    serialize_check( serialize::Log2<1>::result == 0 );
    serialize_check( serialize::Log2<2>::result == 1 );
    serialize_check( serialize::Log2<3>::result == 1 );
    serialize_check( serialize::Log2<4>::result == 2 );
    serialize_check( serialize::Log2<0xFFFFFFFF>::result == 31 );
    serialize_check( serialize::Log2<0x100000000ULL>::result == 32 );
    serialize_check( serialize::Log2<0xFFFFFFFFFFFFFFFFULL>::result == 63 );

    serialize_check( ( serialize::BitsRequired<0, 0>::result ) == 0 );
    serialize_check( ( serialize::BitsRequired<0, 1>::result ) == 1 );
    serialize_check( ( serialize::BitsRequired<0, 255>::result ) == 8 );
    serialize_check( ( serialize::BitsRequired<0, 4294967295LL>::result ) == 32 );
    serialize_check( ( serialize::BitsRequired<0, 4294967296LL>::result ) == 33 );
    serialize_check( ( serialize::BitsRequired<-5000000000LL, 5000000000LL>::result ) == 34 );
    serialize_check( ( serialize::BitsRequired<INT64_MIN, INT64_MAX>::result ) == 64 );

    // and it agrees with the runtime helper wherever both are defined
    serialize_check( ( serialize::BitsRequired<0, 4294967296LL>::result ) == serialize::bits_required64( 0, 4294967296ULL ) );
    serialize_check( ( serialize::BitsRequired<-5000000000LL, 5000000000LL>::result ) == serialize::bits_required64( uint64_t( -5000000000LL ), uint64_t( 5000000000LL ) ) );
    serialize_check( ( serialize::BitsRequired<INT64_MIN, INT64_MAX>::result ) == serialize::bits_required64( uint64_t( INT64_MIN ), uint64_t( INT64_MAX ) ) );
}

inline void test_bits_required64()
{
    serialize_check( serialize::bits_required64( 0, 0 ) == 0 );
    serialize_check( serialize::bits_required64( 0, 1 ) == 1 );
    serialize_check( serialize::bits_required64( 0, 255 ) == 8 );
    serialize_check( serialize::bits_required64( 0, 4294967295ULL ) == 32 );
    serialize_check( serialize::bits_required64( 0, 4294967296ULL ) == 33 );
    serialize_check( serialize::bits_required64( 0, ( 1ULL << 40 ) ) == 41 );
    serialize_check( serialize::bits_required64( 0, 0xFFFFFFFFFFFFFFFFULL ) == 64 );
    serialize_check( serialize::bits_required64( uint64_t(INT64_MIN), uint64_t(INT64_MAX) ) == 64 );
    serialize_check( serialize::bits_required64( uint64_t(-5000000000LL), uint64_t(+5000000000LL) ) == 34 );
}

inline void test_bits_required128()
{
    typedef serialize::uint128_t u128;

    serialize_check( serialize::bits_required128( u128( 0 ), u128( 0 ) ) == 0 );
    serialize_check( serialize::bits_required128( u128( 0 ), u128( 1 ) ) == 1 );
    serialize_check( serialize::bits_required128( u128( 0 ), u128( 255 ) ) == 8 );
    serialize_check( serialize::bits_required128( u128( 0 ), u128( 4294967295ULL ) ) == 32 );
    serialize_check( serialize::bits_required128( u128( 0 ), u128( 4294967296ULL ) ) == 33 );
    serialize_check( serialize::bits_required128( u128( 0 ), u128( 0xFFFFFFFFFFFFFFFFULL ) ) == 64 );

    // the boundary the 64 bit helper cannot reach: one past a full low lane needs the high lane
    serialize_check( serialize::bits_required128( u128( 0 ), u128( 1 ) << 64 ) == 65 );
    serialize_check( serialize::bits_required128( u128( 0 ), ( u128( 1 ) << 127 ) ) == 128 );
    serialize_check( serialize::bits_required128( u128( 0 ), ~u128( 0 ) ) == 128 );

    // the two helpers must agree wherever the range fits 64 bits, or the wire identity claim in
    // STANDARD.md is false and serialize_int128 would silently disagree with serialize_int64
    serialize_check( serialize::bits_required128( u128( 0 ), u128( 4294967296ULL ) ) == serialize::bits_required64( 0, 4294967296ULL ) );
    serialize_check( serialize::bits_required128( u128( 0 ), u128( ( 1ULL << 40 ) ) ) == serialize::bits_required64( 0, ( 1ULL << 40 ) ) );

    // NEGATIVE BOUNDS MUST ARRIVE SIGN EXTENDED, which is what the codec does — it converts
    // serialize::int128_t bounds straight to the unsigned domain. This is the same 34 bits the 64
    // bit helper reports for the same signed range.
    serialize_check( serialize::bits_required128( u128( serialize::int128_t( -5000000000LL ) ), u128( serialize::int128_t( +5000000000LL ) ) ) == 34 );

    // AND THE TRAP IT WOULD BE EASY TO WALK INTO, pinned so nobody "fixes" the conversion:
    // widening an ALREADY WRAPPED uint64_t bound zero extends instead of sign extending, so the
    // range comes out just under 2^128 and the field would cost 128 bits instead of 34. Correct
    // arithmetic on the wrong input — no assert would ever fire.
    serialize_check( serialize::bits_required128( u128( uint64_t(-5000000000LL) ), u128( uint64_t(+5000000000LL) ) ) == 128 );

    // a range wider than 2^127: the subtraction must run in the unsigned domain or this wraps wrong
    serialize_check( serialize::bits_required128( u128( 1 ), ~u128( 0 ) ) == 128 );
}

inline void test_zigzag()
{
    serialize_check( serialize::signed_to_unsigned( 0 ) == 0 );
    serialize_check( serialize::signed_to_unsigned( -1 ) == 1 );
    serialize_check( serialize::signed_to_unsigned( +1 ) == 2 );
    serialize_check( serialize::signed_to_unsigned( -2 ) == 3 );
    serialize_check( serialize::signed_to_unsigned( +2 ) == 4 );
    serialize_check( serialize::signed_to_unsigned( INT32_MAX ) == 0xFFFFFFFE );
    serialize_check( serialize::signed_to_unsigned( INT32_MIN ) == 0xFFFFFFFF );

    serialize_check( serialize::unsigned_to_signed( 0 ) == 0 );
    serialize_check( serialize::unsigned_to_signed( 1 ) == -1 );
    serialize_check( serialize::unsigned_to_signed( 2 ) == +1 );
    serialize_check( serialize::unsigned_to_signed( 3 ) == -2 );
    serialize_check( serialize::unsigned_to_signed( 4 ) == +2 );
    serialize_check( serialize::unsigned_to_signed( 0xFFFFFFFE ) == INT32_MAX );
    serialize_check( serialize::unsigned_to_signed( 0xFFFFFFFF ) == INT32_MIN );

    const int32_t values[] = { 0, -1, +1, -2, +2, 12345, -12345, INT32_MAX, INT32_MIN };

    for ( int i = 0; i < (int) ( sizeof(values) / sizeof(values[0]) ); i++ )
    {
        serialize_check( serialize::unsigned_to_signed( serialize::signed_to_unsigned( values[i] ) ) == values[i] );
    }
}

const int MaxItems = 11;

struct TestData
{
    TestData()
    {
        memset( this, 0, sizeof( TestData ) );
    }

    int a,b,c;
    uint32_t d : 8;
    uint32_t e : 8;
    uint32_t f : 8;
    bool g;
    int numItems;
    int items[MaxItems];
#if !SERIALIZE_NO_FLOAT
    float float_value;
    float compressed_float_value;
    double double_value;
#endif // !SERIALIZE_NO_FLOAT
    uint8_t uint8_value;
    uint16_t uint16_value;
    uint32_t uint32_value;
    uint64_t uint64_value;
    int int_relative;
    int64_t int64_full;
    int64_t int64_range;
    uint8_t bytes[17];
    char string[256];
};

struct TestContext
{
    int min;
    int max;
};

struct TestObject
{
    TestData data;

    void Init()
    {
        data.a = 1;
        data.b = -2;
        data.c = 150;
        data.d = 55;
        data.e = 255;
        data.f = 127;
        data.g = true;

        data.numItems = MaxItems / 2;
        for ( int i = 0; i < data.numItems; ++i )
            data.items[i] = i + 10;

#if !SERIALIZE_NO_FLOAT
        data.compressed_float_value = 2.13f;
        data.float_value = 3.1415926f;
        data.double_value = 1 / 3.0;
#endif // !SERIALIZE_NO_FLOAT
        data.uint8_value = 123;
        data.uint16_value = 0x1234;
        data.uint32_value = 0x12345678;
        data.uint64_value = 0x1234567898765432L;
        data.int_relative = 5;
        data.int64_full = -123456789012345LL;
        data.int64_range = 4123456789LL;

        for ( int i = 0; i < (int) sizeof( data.bytes ); ++i )
            data.bytes[i] = (uint8_t) ( i + 5 ) * 13;

        serialize_copy_string( data.string, "hello world!", sizeof(data.string) - 1 );
    }

    template <typename Stream> bool Serialize( Stream & stream )
    {
        const TestContext & context = *(const TestContext*) stream.GetContext();

        serialize_int( stream, data.a, context.min, context.max );
        serialize_int( stream, data.b, context.min, context.max );

        serialize_int( stream, data.c, -100, 10000 );

        // d, e and f are bit fields, which the macros support: the decoded value is assigned to the field.
        // GCC's -Wconversion judges an assignment to a bit field by the field's width and reports it
        // however the conversion is spelled, so it is silenced here, where the bit fields are, and nowhere else
#if defined( __GNUC__ ) && !defined( __clang__ )
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#endif
        serialize_bits( stream, data.d, 6 );
        serialize_bits( stream, data.e, 8 );
        serialize_bits( stream, data.f, 7 );
#if defined( __GNUC__ ) && !defined( __clang__ )
#pragma GCC diagnostic pop
#endif

        serialize_align( stream );

        serialize_bool( stream, data.g );

        serialize_int( stream, data.numItems, 0, MaxItems - 1 );
        for ( int i = 0; i < data.numItems; ++i )
            serialize_bits( stream, data.items[i], 8 );

#if !SERIALIZE_NO_FLOAT
        serialize_float( stream, data.float_value );

        serialize_compressed_float( stream, data.compressed_float_value, 0, 10, 0.01 );

        serialize_double( stream, data.double_value );
#endif // !SERIALIZE_NO_FLOAT

        serialize_uint8( stream, data.uint8_value );
        serialize_uint16( stream, data.uint16_value );
        serialize_uint32( stream, data.uint32_value );
        serialize_uint64( stream, data.uint64_value );

        serialize_int_relative( stream, data.a, data.int_relative );

        serialize_int64( stream, data.int64_full, INT64_MIN, INT64_MAX );
        serialize_int64( stream, data.int64_range, -5000000000LL, +5000000000LL );

        serialize_bytes( stream, data.bytes, sizeof( data.bytes ) );

        serialize_string( stream, data.string, sizeof( data.string ) );

        return true;
    }

    bool operator == ( const TestObject & other ) const
    {
        return memcmp( &data, &other.data, sizeof( TestData ) ) == 0;
    }

    bool operator != ( const TestObject & other ) const
    {
        return ! ( *this == other );
    }
};

inline void test_serialize()
{
    const int BufferSize = 1024;

    uint8_t buffer[BufferSize];

    TestContext context;
    context.min = -10;
    context.max = +10;

    serialize::WriteStream writeStream( buffer, BufferSize );

    TestObject writeObject;
    writeObject.Init();
    writeStream.SetContext( &context );
    writeObject.Serialize( writeStream );
    writeStream.Flush();

    const int bytesWritten = (int) writeStream.GetBytesProcessed();

    memset( buffer + bytesWritten, 0, (size_t) ( BufferSize - bytesWritten ) );

    TestObject readObject;
    serialize::ReadStream readStream( buffer, bytesWritten );
    readStream.SetContext( &context );
    readObject.Serialize( readStream );

    serialize_check( readObject == writeObject );
}

bool ReadFunction( serialize::ReadStream & readStream )
{
    // IMPORTANT: You wouldn't normally write a read function like this, but I'm just checking each value as it's read in
    // Note that the only thing the read function has to have is to return bool: true on success, false on failing to read.
    // This is important because protects you from maliciously crafted packets.

    {
        uint32_t value;
        read_bits( readStream, value, 4 );
        serialize_check( value == 13 );
    }

    {
        bool value;
        read_bool( readStream, value );
        serialize_check( value == true );
    }

    {
        uint8_t value;
        read_uint8( readStream, value );
        serialize_check( value == 255 );
    }

    {
        uint16_t value;
        read_uint16( readStream, value );
        serialize_check( value == 65535 );
    }

    {
        uint32_t value;
        read_uint32( readStream, value );
        serialize_check( value == 0xFFFFFFFF );
    }

    {
        uint64_t value;
        read_uint64( readStream, value );
        serialize_check( value == 0xFFFFFFFFFFFFFFFFULL );      // i am very full
    }

    {
        int value;
        read_int( readStream, value, 10, 90 );
        serialize_check( value == 55 );
    }

    {
        int64_t value;
        read_int64( readStream, value, -60000000000LL, 60000000000LL );
        serialize_check( value == -50000000001LL );
    }

    {
        int64_t value = 0;
        read_fixed( readStream, value, 48, 16, -100000, +100000 );
        serialize_check( value == int64_t( 12345 ) * 65536 + 32768 );       // 12345.5 in Q48.16
    }

    {
        serialize::uint128_t value = 0;
        read_uint128( readStream, value );
        serialize_check( value == ( ( serialize::uint128_t( 0x0123456789ABCDEFULL ) << 64 ) | 0xFEDCBA9876543210ULL ) );
    }

#if !SERIALIZE_NO_FLOAT
    {
        float value;
        read_float( readStream, value );
        serialize_check( value == 100.0f );
    }

    {
        double value;
        read_double( readStream, value );
        serialize_check( value == 1000000000.0 );
    }
#endif // !SERIALIZE_NO_FLOAT

    {
        char value[5];
        read_bytes( readStream, value, 5 );
        serialize_check( value[0] == 1 );
        serialize_check( value[1] == 2 );
        serialize_check( value[2] == 3 );
        serialize_check( value[3] == 4 );
        serialize_check( value[4] == 5 );
    }

    {
        char string[10];
        read_string( readStream, string, 10 );
        serialize_check( string[0] == 'h' );
        serialize_check( string[1] == 'e' );
        serialize_check( string[2] == 'l' );
        serialize_check( string[3] == 'l' );
        serialize_check( string[4] == 'o' );
        serialize_check( string[5] == '\0' );
    }

    read_align( readStream );

    TestContext context;
    context.min = -10;
    context.max = +10;

    readStream.SetContext( &context );
    {
        TestObject expectedObject;
        expectedObject.Init();

        TestObject readObject;

        read_object( readStream, readObject );

        serialize_check( readObject == expectedObject );
    }

    {
        int value;
        read_int_relative( readStream, 100, value );
        serialize_check( value == 105 );
    }

    return true;
}

// U15 (IMPLEMENTING.md): a split write form is an allowed extra only if it is wire-identical
// to its unified twin, from every start offset. The pair below writes the same fields once
// through the serialize_ macros and once through the write_ macros, after a prefix of 0 to 63
// bits, so every form starts at every position within a 64 bit word, the alignment and the
// word carry included.

struct WireIdenticalObject
{
    uint32_t a;
    int32_t b;

    template <typename Stream> bool Serialize( Stream & stream )
    {
        serialize_bits( stream, a, 7 );
        serialize_int( stream, b, -50, 50 );
        return true;
    }
};

struct WireIdenticalFields
{
    uint32_t bits_value;
    uint64_t bits64_value;
    bool bool_value;
    uint8_t uint8_value;
    uint16_t uint16_value;
    uint32_t uint32_value;
    uint64_t uint64_value;
    int32_t int_value;
    int32_t degenerate_value;
    int32_t int_full_value;
    int64_t int64_value;
    int64_t int64_degenerate_value;
    int64_t int64_full_value;
    serialize::int128_t int128_value;
    serialize::int128_t int128_degenerate_value;
    serialize::int128_t int128_full_value;
    int64_t fixed_value;
    int64_t fixed_degenerate_value;
    serialize::uint128_t uint128_value;
#if !SERIALIZE_NO_FLOAT
    float float_value;
    double double_value;
#endif // !SERIALIZE_NO_FLOAT
    uint8_t bytes_value[7];
    char string_value[16];
    WireIdenticalObject object_value;
    int relative_value;

    void Init()
    {
        bits_value = 21;
        bits64_value = 0x1FFFFFFFFULL;
        bool_value = true;
        uint8_value = 0xA5;
        uint16_value = 0xBEEF;
        uint32_value = 0xDEADBEEF;
        uint64_value = 0xFFFFFFFFFFFFFFFFULL;
        int_value = -17;
        degenerate_value = 9;
        int_full_value = -2147483647 - 1;
        int64_value = -50000000001LL;
        int64_degenerate_value = -77;
        int64_full_value = 9223372036854775807LL;
        int128_value = serialize::int128_t( -123456789LL );
        int128_degenerate_value = serialize::int128_t( 1234567890123LL );
        // the low 64 bits of the full 128 bit range's top, above the int64 bounds: every group carries
        int128_full_value = serialize::int128_t( ( serialize::uint128_t( 0x7EDCBA9876543210ULL ) << 64 ) | 0x0123456789ABCDEFULL );
        fixed_value = int64_t( 12345 ) * 65536 + 32768;
        fixed_degenerate_value = int64_t( 7 ) * 65536;
        uint128_value = ( serialize::uint128_t( 0x0123456789ABCDEFULL ) << 64 ) | 0xFEDCBA9876543210ULL;
#if !SERIALIZE_NO_FLOAT
        float_value = 3.1415926f;
        double_value = -0.0;
#endif // !SERIALIZE_NO_FLOAT
        for ( int i = 0; i < (int) sizeof( bytes_value ); i++ )
            bytes_value[i] = (uint8_t) ( 0x30 + i * 37 );
        memset( string_value, 0, sizeof( string_value ) );
        serialize_copy_string( string_value, "golden", sizeof( string_value ) );
        object_value.a = 99;
        object_value.b = -42;
        relative_value = 105;
    }
};

static serialize::int128_t wire_identical_int128_min()
{
    return serialize::int128_t( serialize::uint128_t( 1 ) << 127 );
}

static serialize::int128_t wire_identical_int128_max()
{
    return serialize::int128_t( ( serialize::uint128_t( 1 ) << 127 ) - serialize::uint128_t( 1 ) );
}

static void wire_identical_prefix( serialize::WriteStream & stream, int offset )
{
    int remaining = offset;
    while ( remaining > 0 )
    {
        const int bits = remaining > 32 ? 32 : remaining;
        uint32_t pattern = bits == 32 ? 0x5A5A5A5Au : ( 0x5A5A5A5Au & ( ( 1u << bits ) - 1 ) );
        stream.SerializeBits( pattern, bits );
        remaining -= bits;
    }
}

template <typename Stream> bool wire_identical_unified( Stream & stream, WireIdenticalFields & f )
{
    serialize_bits( stream, f.bits_value, 5 );
    serialize_bits( stream, f.bits64_value, 33 );
    serialize_bool( stream, f.bool_value );
    serialize_uint8( stream, f.uint8_value );
    serialize_uint16( stream, f.uint16_value );
    serialize_uint32( stream, f.uint32_value );
    serialize_uint64( stream, f.uint64_value );
    serialize_int( stream, f.int_value, -100, 100 );
    serialize_int( stream, f.degenerate_value, 9, 9 );
    serialize_int( stream, f.int_full_value, ( -2147483647 - 1 ), 2147483647 );
    serialize_int64( stream, f.int64_value, -60000000000LL, 60000000000LL );
    serialize_int64( stream, f.int64_degenerate_value, -77, -77 );
    serialize_int64( stream, f.int64_full_value, ( -9223372036854775807LL - 1 ), 9223372036854775807LL );
    serialize_int128( stream, f.int128_value, serialize::int128_t( -9223372036854775807LL - 1 ), serialize::int128_t( 9223372036854775807LL ) );
    serialize_int128( stream, f.int128_degenerate_value, serialize::int128_t( 1234567890123LL ), serialize::int128_t( 1234567890123LL ) );
    serialize_int128( stream, f.int128_full_value, wire_identical_int128_min(), wire_identical_int128_max() );
    serialize_fixed( stream, f.fixed_value, 48, 16, -100000, +100000 );
    serialize_fixed( stream, f.fixed_degenerate_value, 48, 16, 7, 7 );
    serialize_uint128( stream, f.uint128_value );
#if !SERIALIZE_NO_FLOAT
    serialize_float( stream, f.float_value );
    serialize_double( stream, f.double_value );
#endif // !SERIALIZE_NO_FLOAT
    serialize_bytes( stream, f.bytes_value, (int) sizeof( f.bytes_value ) );
    serialize_string( stream, f.string_value, (int) sizeof( f.string_value ) );
    serialize_align( stream );
    serialize_object( stream, f.object_value );
    serialize_int_relative( stream, 100, f.relative_value );
    serialize_end( stream );
    return true;
}

static void wire_identical_split( serialize::WriteStream & stream, WireIdenticalFields & f )
{
    write_bits( stream, f.bits_value, 5 );
    write_bits( stream, f.bits64_value, 33 );
    write_bool( stream, f.bool_value );
    write_uint8( stream, f.uint8_value );
    write_uint16( stream, f.uint16_value );
    write_uint32( stream, f.uint32_value );
    write_uint64( stream, f.uint64_value );
    write_int( stream, f.int_value, -100, 100 );
    write_int( stream, f.degenerate_value, 9, 9 );
    write_int( stream, f.int_full_value, ( -2147483647 - 1 ), 2147483647 );
    write_int64( stream, f.int64_value, -60000000000LL, 60000000000LL );
    write_int64( stream, f.int64_degenerate_value, -77, -77 );
    write_int64( stream, f.int64_full_value, ( -9223372036854775807LL - 1 ), 9223372036854775807LL );
    write_int128( stream, f.int128_value, serialize::int128_t( -9223372036854775807LL - 1 ), serialize::int128_t( 9223372036854775807LL ) );
    write_int128( stream, f.int128_degenerate_value, serialize::int128_t( 1234567890123LL ), serialize::int128_t( 1234567890123LL ) );
    write_int128( stream, f.int128_full_value, wire_identical_int128_min(), wire_identical_int128_max() );
    write_fixed( stream, f.fixed_value, 48, 16, -100000, +100000 );
    write_fixed( stream, f.fixed_degenerate_value, 48, 16, 7, 7 );
    write_uint128( stream, f.uint128_value );
#if !SERIALIZE_NO_FLOAT
    write_float( stream, f.float_value );
    write_double( stream, f.double_value );
#endif // !SERIALIZE_NO_FLOAT
    write_bytes( stream, f.bytes_value, (int) sizeof( f.bytes_value ) );
    write_string( stream, f.string_value, (int) sizeof( f.string_value ) );
    write_align( stream );
    write_object( stream, f.object_value );
    write_int_relative( stream, 100, f.relative_value );
    write_end( stream );
}

inline void test_write_forms_wire_identical()
{
    const int BufferSize = 256;

    for ( int offset = 0; offset < 64; offset++ )
    {
        uint8_t unified_buffer[BufferSize];
        uint8_t split_buffer[BufferSize];
        memset( unified_buffer, 0xCD, sizeof( unified_buffer ) );
        memset( split_buffer, 0xCD, sizeof( split_buffer ) );

        WireIdenticalFields unified_fields;
        unified_fields.Init();
        serialize::WriteStream unified( unified_buffer, BufferSize );
        wire_identical_prefix( unified, offset );
        serialize_check( wire_identical_unified( unified, unified_fields ) );
        unified.Flush();

        WireIdenticalFields split_fields;
        split_fields.Init();
        serialize::WriteStream split( split_buffer, BufferSize );
        wire_identical_prefix( split, offset );
        wire_identical_split( split, split_fields );
        split.Flush();

        serialize_check( unified.GetBitsProcessed() == split.GetBitsProcessed() );
        serialize_check( unified.GetBytesProcessed() == split.GetBytesProcessed() );
        serialize_check( memcmp( unified_buffer, split_buffer, (size_t) unified.GetBytesProcessed() ) == 0 );
    }
}

inline void test_read_write()
{
    const int BufferSize = 10 * 1024;

    uint8_t buffer[BufferSize];

    int bytesWritten = 0;

    // write to the buffer
    {
        serialize::WriteStream writeStream;
        writeStream.Initialize( buffer, BufferSize );

        write_bits( writeStream, 13, 4 );
        write_bool( writeStream, true );
        write_uint8( writeStream, 255 );
        write_uint16( writeStream, 65535 );
        write_uint32( writeStream, 0xFFFFFFFF );
        write_uint64( writeStream, 0xFFFFFFFFFFFFFFFFULL );
        write_int( writeStream, 55, 10, 90 );
        write_int64( writeStream, -50000000001LL, -60000000000LL, 60000000000LL );

        int64_t fixed_point_value = int64_t( 12345 ) * 65536 + 32768;               // 12345.5 in Q48.16
        write_fixed( writeStream, fixed_point_value, 48, 16, -100000, +100000 );

        serialize::uint128_t big_value = ( serialize::uint128_t( 0x0123456789ABCDEFULL ) << 64 ) | 0xFEDCBA9876543210ULL;
        write_uint128( writeStream, big_value );

#if !SERIALIZE_NO_FLOAT
        write_float( writeStream, 100.0f );
        write_double( writeStream, 1000000000.0f );
#endif // !SERIALIZE_NO_FLOAT

        char data[5] = { 1, 2, 3, 4, 5 };
        write_bytes( writeStream, data, 5 );

        const char * string = "hello";
        write_string( writeStream, string, 10 );

        write_align( writeStream );

        TestContext context;
        context.min = -10;
        context.max = +10;

        writeStream.SetContext( &context );

        TestObject object;
        object.Init();

        write_object( writeStream, object );

        write_int_relative( writeStream, 100, 105 );

        writeStream.Flush();

        bytesWritten = (int) writeStream.GetBytesProcessed();

        memset( buffer + bytesWritten, 0, (size_t) ( BufferSize - bytesWritten ) );
    }

    // read from the buffer
    {
        serialize::ReadStream readStream;
        readStream.Initialize( buffer, bytesWritten );
        serialize_check( ReadFunction( readStream ) );
    }
}

inline void test_serialize_integer_validation()
{
    // bits_required(0,5) is 3 bits, so a malicious packet can encode 6 or 7. reads must reject values above max.
    uint8_t buffer[4 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

    serialize::WriteStream writeStream( buffer, 8 );
    uint32_t out_of_range = 7;
    writeStream.SerializeBits( out_of_range, 3 );
    writeStream.Flush();

    serialize::ReadStream readStream( buffer, 4 );
    int32_t value = 0;
    serialize_check( readStream.SerializeInteger( value, 0, 5 ) == false );
}

inline void test_serialize_degenerate_range()
{
    // STANDARD.md: a degenerate range where min == max costs ZERO BITS -- the
    // value is known from the range alone and nothing is written. This is not
    // a curiosity: schema emits it for empty enums and empty types.
    //
    // The library used to assert( min < max ), so a debug build aborted on
    // exactly the case the format defines and the release build handled
    // correctly. This test is here so debug and release cannot drift apart
    // again.
    uint8_t buffer[16] = { 0 };

    serialize::WriteStream writeStream( buffer, 16 );
    int32_t degenerate = 5;
    int32_t after = 3;
    serialize_check( writeStream.SerializeInteger( degenerate, 5, 5 ) );
    serialize_check( writeStream.GetBitsProcessed() == 0 );      // nothing written
    serialize_check( writeStream.SerializeInteger( after, 0, 7 ) );
    serialize_check( writeStream.GetBitsProcessed() == 3 );      // the NEXT field starts at bit 0
    writeStream.Flush();

    serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
    int32_t read_degenerate = 0;
    int32_t read_after = 0;
    serialize_check( readStream.SerializeInteger( read_degenerate, 5, 5 ) );
    serialize_check( read_degenerate == 5 );                     // recovered from the range
    serialize_check( readStream.GetBitsProcessed() == 0 );
    serialize_check( readStream.SerializeInteger( read_after, 0, 7 ) );
    serialize_check( read_after == 3 );

    // and the measure stream must agree that it costs nothing
    serialize::MeasureStream measureStream;
    int32_t measured = 5;
    serialize_check( measureStream.SerializeInteger( measured, 5, 5 ) );
    serialize_check( measureStream.GetBitsProcessed() == 0 );
}

inline void test_serialize_degenerate_range_64()
{
    // The 64 bit twin of the test above, and it did NOT hold when written.
    //
    // 1.6.x relaxed the degenerate range in nine places and missed the 64 bit
    // path entirely: SerializeInteger64 had no bits == 0 early return, so it
    // fell through to WriteBits( value, 0 ) -- which asserts bits > 0 -- while
    // serialize_int64, read_int64 and write_int64 all asserted min < max above
    // it, stricter than the very method they call (SerializeInteger64 already
    // asserted min <= max). So C++ aborted on a degenerate 64 bit range that
    // C, C#, Go and Rust all accept, and the divergence was invisible because
    // no vector in the family used one.
    //
    // The bounds below are deliberately wider than 2^32 so the field would
    // take the two-dword path if it took any path at all.
    uint8_t buffer[16] = { 0 };

    const int64_t point = int64_t(1) << 40;

    serialize::WriteStream writeStream( buffer, 16 );
    int64_t degenerate = point;
    int32_t after = 3;
    serialize_check( writeStream.SerializeInteger64( degenerate, point, point ) );
    serialize_check( writeStream.GetBitsProcessed() == 0 );      // nothing written
    serialize_check( writeStream.SerializeInteger( after, 0, 7 ) );
    serialize_check( writeStream.GetBitsProcessed() == 3 );      // the NEXT field starts at bit 0
    writeStream.Flush();

    serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
    int64_t read_degenerate = 0;
    int32_t read_after = 0;
    serialize_check( readStream.SerializeInteger64( read_degenerate, point, point ) );
    serialize_check( read_degenerate == point );                 // recovered from the range
    serialize_check( readStream.GetBitsProcessed() == 0 );
    serialize_check( readStream.SerializeInteger( read_after, 0, 7 ) );
    serialize_check( read_after == 3 );

    serialize::MeasureStream measureStream;
    int64_t measured = point;
    serialize_check( measureStream.SerializeInteger64( measured, point, point ) );
    serialize_check( measureStream.GetBitsProcessed() == 0 );
}

template <typename Stream> bool DegenerateInt128Serialize( Stream & stream, serialize::int128_t & value, serialize::int128_t point )
{
    serialize_int128( stream, value, point, point );
    return true;
}

inline void test_serialize_degenerate_range_128()
{
    // The 128 bit twin, and the width where the same omission survived longest: SerializeInteger128
    // had no bits == 0 early return, so a degenerate range reached WriteBits( group0, 0 ) on write
    // and ReadBits( 0 ) on read -- both of which assert bits > 0 -- while serialize_int128,
    // read_int128 and write_int128 asserted min < max above them, stricter than the standard and
    // than every narrower width in this header. min <= max is the legal relation on every ranged
    // operation, in every build mode.
    //
    // The point below is the conformance corpus's int128 vector: 2^100 + 7, far past 64 bits, so
    // the field would take the multi-group path if it took any path at all.
    uint8_t buffer[16] = { 0 };

    const serialize::int128_t point = ( serialize::int128_t(1) << 100 ) + 7;

    serialize::WriteStream writeStream( buffer, 16 );
    serialize::int128_t degenerate = point;
    int32_t after = 3;
    serialize_check( DegenerateInt128Serialize( writeStream, degenerate, point ) );
    serialize_check( writeStream.GetBitsProcessed() == 0 );      // nothing written
    serialize_check( writeStream.SerializeInteger( after, 0, 7 ) );
    serialize_check( writeStream.GetBitsProcessed() == 3 );      // the NEXT field starts at bit 0
    writeStream.Flush();

    serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
    serialize::int128_t read_degenerate = 0;
    int32_t read_after = 0;
    serialize_check( DegenerateInt128Serialize( readStream, read_degenerate, point ) );
    serialize_check( read_degenerate == point );                 // recovered from the range
    serialize_check( readStream.GetBitsProcessed() == 0 );
    serialize_check( readStream.SerializeInteger( read_after, 0, 7 ) );
    serialize_check( read_after == 3 );

    serialize::MeasureStream measureStream;
    serialize::int128_t measured = point;
    serialize_check( DegenerateInt128Serialize( measureStream, measured, point ) );
    serialize_check( measureStream.GetBitsProcessed() == 0 );
}

inline void test_serialize_integer_full_range()
{
    // ranges wider than 2^31 overflow if [min,max] arithmetic is done signed (undefined behavior)
    const int32_t values[] = { INT32_MIN, INT32_MIN + 1, -1, 0, +1, INT32_MAX - 1, INT32_MAX };

    for ( int i = 0; i < (int) ( sizeof(values) / sizeof(values[0]) ); i++ )
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        serialize_check( writeStream.SerializeInteger( values[i], INT32_MIN, INT32_MAX ) == true );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        int32_t value = 0;
        serialize_check( readStream.SerializeInteger( value, INT32_MIN, INT32_MAX ) == true );
        serialize_check( value == values[i] );
    }

    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        serialize_check( writeStream.SerializeInteger( 1000000000, -2000000000, 2000000000 ) == true );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        int32_t value = 0;
        serialize_check( readStream.SerializeInteger( value, -2000000000, 2000000000 ) == true );
        serialize_check( value == 1000000000 );
    }
}

inline void test_serialize_int64_full_range()
{
    // ranges wider than 2^63 overflow if [min,max] arithmetic is done signed (undefined behavior)
    {
        const int64_t values[] = { INT64_MIN, INT64_MIN + 1, -1, 0, +1, INT64_MAX - 1, INT64_MAX };

        for ( int i = 0; i < (int) ( sizeof(values) / sizeof(values[0]) ); i++ )
        {
            uint8_t buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

            serialize::WriteStream writeStream( buffer, 16 );
            serialize_check( writeStream.SerializeInteger64( values[i], INT64_MIN, INT64_MAX ) == true );
            writeStream.Flush();

            serialize::ReadStream readStream( buffer, 16 );
            int64_t value = 0;
            serialize_check( readStream.SerializeInteger64( value, INT64_MIN, INT64_MAX ) == true );
            serialize_check( value == values[i] );
        }
    }

    // ranges spanning more than 32 bits use the two dword path
    {
        const int64_t min = -5000000000LL;
        const int64_t max = +5000000000LL;
        const int64_t values[] = { min, min + 1, -1, 0, +1, 4123456789LL, max - 1, max };

        for ( int i = 0; i < (int) ( sizeof(values) / sizeof(values[0]) ); i++ )
        {
            uint8_t buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

            serialize::WriteStream writeStream( buffer, 16 );
            serialize_check( writeStream.SerializeInteger64( values[i], min, max ) == true );
            writeStream.Flush();

            serialize::ReadStream readStream( buffer, 16 );
            int64_t value = 0;
            serialize_check( readStream.SerializeInteger64( value, min, max ) == true );
            serialize_check( value == values[i] );
        }
    }

    // small ranges use the single dword path and the minimal number of bits
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        serialize_check( writeStream.SerializeInteger64( 55, -100, +100 ) == true );
        writeStream.Flush();

        serialize_check( writeStream.GetBitsProcessed() == 8 );        // bits_required64(-100,100) == 8, same as the 32 bit path

        serialize::ReadStream readStream( buffer, 8 );
        int64_t value = 0;
        serialize_check( readStream.SerializeInteger64( value, -100, +100 ) == true );
        serialize_check( value == 55 );
    }
}

inline void test_serialize_int64_validation()
{
    // a malicious packet can smuggle an out of range value into the bit headroom of the two dword path. reads must reject it.
    {
        uint8_t buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 16 );
        const uint64_t out_of_range = ( 1ULL << 34 ) + 5;               // range [0, 2^34] is 35 bits, so values above 2^34 fit in the headroom
        uint32_t lo = uint32_t( out_of_range & 0xFFFFFFFF );
        uint32_t hi = uint32_t( out_of_range >> 32 );
        writeStream.SerializeBits( lo, 32 );
        writeStream.SerializeBits( hi, 3 );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 16 );
        int64_t value = 0;
        serialize_check( readStream.SerializeInteger64( value, 0, int64_t( 1ULL << 34 ) ) == false );
    }

    // reads past the end of the buffer must fail cleanly
    {
        uint8_t buffer[4 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::ReadStream readStream( buffer, 4 );
        int64_t value = 0;
        serialize_check( readStream.SerializeInteger64( value, INT64_MIN, INT64_MAX ) == false );
    }
}

// every argument of serialize_int, serialize_int64, serialize_bits and their read_ and write_
// forms is evaluated exactly once per successful call, in every build mode and on every stream:
// each argument below is an expression with a side effect, and the side effects are counted.
// value, min, max and bits are each expected once. stream is not counted.

struct ArgumentCounts
{
    int next;
    int mins;
    int maxs;
    int bits;
    int32_t ints[16];               // each call uses the slot at the count of calls before it; room to spare for a miscount
    int64_t int64s[16];
    uint32_t narrow_bits[16];
    uint64_t wide_bits[16];

    ArgumentCounts() : next( 0 ), mins( 0 ), maxs( 0 ), bits( 0 )
    {
        memset( ints, 0, sizeof( ints ) );
        memset( int64s, 0, sizeof( int64s ) );
        memset( narrow_bits, 0, sizeof( narrow_bits ) );
        memset( wide_bits, 0, sizeof( wide_bits ) );
    }

    int64_t Min( int64_t value ) { mins++; return value; }
    int64_t Max( int64_t value ) { maxs++; return value; }
    int Bits( int value ) { bits++; return value; }
};

template <typename Stream> bool serialize_arguments_once( Stream & stream, ArgumentCounts & counts )
{
    serialize_int( stream, counts.ints[counts.next++], counts.Min( -100 ), counts.Max( 100 ) );
    serialize_int64( stream, counts.int64s[counts.next++], counts.Min( -( int64_t( 1 ) << 40 ) ), counts.Max( int64_t( 1 ) << 40 ) );
    serialize_bits( stream, counts.narrow_bits[counts.next++], counts.Bits( 7 ) );
    serialize_bits( stream, counts.wide_bits[counts.next++], counts.Bits( 40 ) );
    return true;
}

template <typename Stream> bool read_arguments_once( Stream & stream, ArgumentCounts & counts )
{
    read_int( stream, counts.ints[counts.next++], counts.Min( -100 ), counts.Max( 100 ) );
    read_int64( stream, counts.int64s[counts.next++], counts.Min( -( int64_t( 1 ) << 40 ) ), counts.Max( int64_t( 1 ) << 40 ) );
    read_bits( stream, counts.narrow_bits[counts.next++], counts.Bits( 7 ) );
    read_bits( stream, counts.wide_bits[counts.next++], counts.Bits( 40 ) );
    return true;
}

template <typename Stream> bool write_arguments_once( Stream & stream, ArgumentCounts & counts )
{
    write_int( stream, counts.ints[counts.next++], counts.Min( -100 ), counts.Max( 100 ) );
    write_int64( stream, counts.int64s[counts.next++], counts.Min( -( int64_t( 1 ) << 40 ) ), counts.Max( int64_t( 1 ) << 40 ) );
    write_bits( stream, counts.narrow_bits[counts.next++], counts.Bits( 7 ) );
    write_bits( stream, counts.wide_bits[counts.next++], counts.Bits( 40 ) );
    return true;
}

inline bool arguments_counted_once( const ArgumentCounts & counts )
{
    return counts.next == 4 && counts.mins == 2 && counts.maxs == 2 && counts.bits == 2;
}

inline void test_serialize_macro_arguments_evaluated_once()
{
    ArgumentCounts written;
    written.ints[0] = -37;
    written.int64s[1] = ( int64_t( 1 ) << 39 ) + 11;
    written.narrow_bits[2] = 100;
    written.wide_bits[3] = ( uint64_t( 1 ) << 39 ) + 3;

    // serialize_ on a write, measure and read stream
    {
        uint8_t buffer[64 + 8] = { 0 };
        serialize::WriteStream writeStream( buffer, 64 );
        ArgumentCounts counts = written;
        serialize_check( serialize_arguments_once( writeStream, counts ) );
        serialize_check( arguments_counted_once( counts ) );
        writeStream.Flush();

        serialize::MeasureStream measureStream;
        ArgumentCounts measured = written;
        serialize_check( serialize_arguments_once( measureStream, measured ) );
        serialize_check( arguments_counted_once( measured ) );

        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        ArgumentCounts read;
        serialize_check( serialize_arguments_once( readStream, read ) );
        serialize_check( arguments_counted_once( read ) );
        serialize_check( read.ints[0] == written.ints[0] );
        serialize_check( read.int64s[1] == written.int64s[1] );
        serialize_check( read.narrow_bits[2] == written.narrow_bits[2] );
        serialize_check( read.wide_bits[3] == written.wide_bits[3] );
    }

    // write_ then read_
    {
        uint8_t buffer[64 + 8] = { 0 };
        serialize::WriteStream writeStream( buffer, 64 );
        ArgumentCounts counts = written;
        serialize_check( write_arguments_once( writeStream, counts ) );
        serialize_check( arguments_counted_once( counts ) );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        ArgumentCounts read;
        serialize_check( read_arguments_once( readStream, read ) );
        serialize_check( arguments_counted_once( read ) );
        serialize_check( read.ints[0] == written.ints[0] );
        serialize_check( read.int64s[1] == written.int64s[1] );
        serialize_check( read.narrow_bits[2] == written.narrow_bits[2] );
        serialize_check( read.wide_bits[3] == written.wide_bits[3] );
    }
}

inline void test_serialize_bytes_validation()
{
    // negative and huge byte counts must be rejected, not overflow the bounds check in bits
    uint8_t buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data
    uint8_t data[16];

    {
        serialize::ReadStream readStream( buffer, 16 );
        serialize_check( readStream.SerializeBytes( data, -1 ) == false );
    }

    {
        serialize::ReadStream readStream( buffer, 16 );
        serialize_check( readStream.SerializeBytes( data, 1 << 29 ) == false );
    }
}

inline void test_string_read_validation()
{
    // STANDARD.md, "Readers must refuse malformed string payloads" (adopted 2026-08-15).
    // Every refused stream below is DOCTORED with raw bit operations — no conforming
    // writer can produce it — and the refusal binds in every build mode. Proven
    // red-then-green: against the pre-ruling reader, every doctored stream here was
    // ACCEPTED (harness run recorded with the ruling batch); with the refusals in
    // place they are REFUSED, and the valid-content controls are unchanged.

    const int BufferSize = 16;

    // invalid UTF-8: 0xFF can never appear anywhere in well-formed UTF-8
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream writeStream( buffer, sizeof( buffer ) );
        int32_t length = 3;
        serialize_check( writeStream.SerializeInteger( length, 0, BufferSize - 1 ) );
        const uint8_t payload[3] = { 0xFF, 0xFE, 0xFF };
        serialize_check( writeStream.SerializeBytes( payload, 3 ) );
        writeStream.Flush();

        char read_back[BufferSize];
        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        serialize_check( serialize::serialize_string_internal( readStream, read_back, BufferSize ) == false );
    }

    // a refused payload still leaves the destination terminated
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream writeStream( buffer, sizeof( buffer ) );
        int32_t length = 15;
        serialize_check( writeStream.SerializeInteger( length, 0, BufferSize - 1 ) );
        uint8_t payload[15];
        memset( payload, 0xFF, sizeof( payload ) );
        serialize_check( writeStream.SerializeBytes( payload, 15 ) );
        writeStream.Flush();

        char read_back[BufferSize];
        memset( read_back, 'X', sizeof( read_back ) );
        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        serialize_check( serialize::serialize_string_internal( readStream, read_back, BufferSize ) == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_INVALID_UTF8 );
        serialize_check( read_back[15] == '\0' );
    }

    // truncated UTF-8: a 3 byte lead as the final transmitted byte
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream writeStream( buffer, sizeof( buffer ) );
        int32_t length = 2;
        serialize_check( writeStream.SerializeInteger( length, 0, BufferSize - 1 ) );
        const uint8_t payload[2] = { 'a', 0xE2 };
        serialize_check( writeStream.SerializeBytes( payload, 2 ) );
        writeStream.Flush();

        char read_back[BufferSize];
        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        serialize_check( serialize::serialize_string_internal( readStream, read_back, BufferSize ) == false );
    }

    // interior NUL: wire length 3, strlen 1 — the TWO-LENGTHS smuggling primitive. A
    // conforming writer derives the length from strlen, so this stream is impossible
    // from conformance; accepted, it hands the application a payload whose wire length
    // and C length disagree, and everything between them travels invisibly.
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream writeStream( buffer, sizeof( buffer ) );
        int32_t length = 3;
        serialize_check( writeStream.SerializeInteger( length, 0, BufferSize - 1 ) );
        const uint8_t payload[3] = { 'a', 0x00, 'b' };
        serialize_check( writeStream.SerializeBytes( payload, 3 ) );
        writeStream.Flush();

        char read_back[BufferSize];
        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        serialize_check( serialize::serialize_string_internal( readStream, read_back, BufferSize ) == false );
    }

    // control: valid multi-byte UTF-8 — 2, 3 and 4 byte sequences, built from explicit
    // bytes so the source file encoding can never change the test — still round trips.
    // The refusal costs no valid stream.
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        char text[BufferSize];
        const uint8_t utf8[11] = { 'h', 0xC3, 0xA9, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, 0x80, 0 };  // h, e-acute, euro sign, U+1F600
        memcpy( text, utf8, sizeof( utf8 ) );

        serialize::WriteStream writeStream( buffer, sizeof( buffer ) );
        serialize_check( serialize::serialize_string_internal( writeStream, text, BufferSize ) );
        writeStream.Flush();

        char read_back[BufferSize];
        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        serialize_check( serialize::serialize_string_internal( readStream, read_back, BufferSize ) );
        serialize_check( strcmp( read_back, text ) == 0 );
    }
}

inline void test_int_relative_validation()
{
    // the absolute tier must reject values that violate the previous < current contract
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        uint32_t six_false_bools = 0;
        writeStream.SerializeBits( six_false_bools, 6 );
        uint32_t bad_current = 50;
        writeStream.SerializeBits( bad_current, 32 );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        int previous = 100;
        int current = 0;
        serialize_check( serialize::serialize_int_relative_internal( readStream, previous, current ) == false );
        serialize_check( current == 0 );        // a refused read writes nothing to the destination
    }

    // a legitimate absolute tier round trip must still succeed
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        int previous = 100;
        int written = 100000;
        serialize_check( serialize::serialize_int_relative_internal( writeStream, previous, written ) == true );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        int current = 0;
        serialize_check( serialize::serialize_int_relative_internal( readStream, previous, current ) == true );
        serialize_check( current == written );
    }

    // the widest gap the domain allows: previous at the floor, current at the top. the difference
    // is 2^31 - 1, so a reader that reconstructs in a 32 bit signed width overflows on it
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        int previous = 0;
        int written = INT32_MAX;
        serialize_check( serialize::serialize_int_relative_internal( writeStream, previous, written ) == true );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        int current = 0;
        serialize_check( serialize::serialize_int_relative_internal( readStream, previous, current ) == true );
        serialize_check( current == written );
    }

    // every tier reconstructs current in a width that cannot wrap and refuses the read when the
    // result leaves the domain. previous sits at the top of the domain, so each tier's smallest
    // legal difference already runs past it: the read must fail and write nothing, never wrap
    {
        const int differences[] = { 1, 2, 6, 22, 278, 4374 };        // the one-bit tier, then the five bounded tiers

        for ( int d = 0; d < (int) ( sizeof(differences) / sizeof(differences[0]) ); d++ )
        {
            uint8_t buffer[8 + 8] = { 0 };      // + 8: read buffer allocations extend 8 bytes past the data

            serialize::WriteStream writeStream( buffer, 8 );
            int prevWrite = 10;
            int curWrite = prevWrite + differences[d];
            serialize_check( serialize::serialize_int_relative_internal( writeStream, prevWrite, curWrite ) == true );
            writeStream.Flush();

            serialize::ReadStream readStream( buffer, 8 );
            int previous = INT32_MAX;           // previous + difference is past the top of the domain
            int current = -1;
            serialize_check( serialize::serialize_int_relative_internal( readStream, previous, current ) == false );
            serialize_check( current == -1 );   // a refused read writes nothing to the destination
        }
    }

    // the absolute tier's 32 raw bits are UNSIGNED: a value with the top bit set is outside the
    // domain, and a reader that takes the group into a signed sequence type accepts it as negative
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        uint32_t six_false_bools = 0;
        writeStream.SerializeBits( six_false_bools, 6 );
        uint32_t top_bit_set = 0x80000000;
        writeStream.SerializeBits( top_bit_set, 32 );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        int previous = 100;
        int current = 0;
        serialize_check( serialize::serialize_int_relative_internal( readStream, previous, current ) == false );
        serialize_check( current == 0 );        // a refused read writes nothing to the destination
    }

    // a destination narrower than the reconstruction must refuse rather than wrap: the absolute
    // tier carries a value inside the domain and above previous that does not fit the destination
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        uint32_t six_false_bools = 0;
        writeStream.SerializeBits( six_false_bools, 6 );
        uint32_t wide_current = 135000;
        writeStream.SerializeBits( wide_current, 32 );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        uint16_t previous = 65000;
        uint16_t current = 65000;
        serialize_check( serialize::serialize_int_relative_internal( readStream, previous, current ) == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize_check( current == 65000 );    // a refused read writes nothing to the destination
    }
}

// STANDARD.md, Reader Obligations: failure is terminal. The first refused read latches the stream,
// and every later read on it fails, consuming no bits and writing no destination, until the stream
// is re-initialized onto a new buffer. Each block below fails a stream a different way and then
// proves a read that would otherwise succeed does not.

inline void test_int_relative_non_canonical()
{
    // STANDARD.md, "int_relative": the writer takes the first tier the difference fits, so the
    // absolute tier carrying a difference a bounded tier would have taken is a second encoding
    // of the same value, refused as non_canonical. Each case writes the absolute tier by hand.
    struct Case { int32_t previous; uint32_t current; serialize::Refusal expected; };
    const Case cases[] =
    {
        { 100, 101, serialize::REFUSAL_NON_CANONICAL },                     // the one-bit tier's difference
        { 100, 100 + 69909, serialize::REFUSAL_NON_CANONICAL },             // the last bounded tier's top
        { 100, 100 + 69910, serialize::REFUSAL_NONE },                      // the first difference only absolute carries
        { 100, 100, serialize::REFUSAL_VALUE_OUT_OF_RANGE },                // not increasing: the domain rule first
        { 2147483647 - 5, 2147483648u, serialize::REFUSAL_VALUE_OUT_OF_RANGE }, // outside the domain, though the difference is small
    };
    for ( int i = 0; i < (int) ( sizeof( cases ) / sizeof( cases[0] ) ); i++ )
    {
        uint8_t buffer[16];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream writeStream( buffer, 8 );
        uint32_t six_false_bools = 0;
        serialize_check( writeStream.SerializeBits( six_false_bools, 6 ) );
        uint32_t current = cases[i].current;
        serialize_check( writeStream.SerializeBits( current, 32 ) );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        int32_t value = -7;
        const bool accepted = serialize::serialize_int_relative_internal( readStream, cases[i].previous, value );
        serialize_check( accepted == ( cases[i].expected == serialize::REFUSAL_NONE ) );
        serialize_check( readStream.GetRefusal() == cases[i].expected );
        if ( accepted )
            serialize_check( value == int32_t( cases[i].current ) );
        else
            serialize_check( value == -7 );
    }

    // REVERSED WITNESS: the canonical encoding of the same value is accepted, and is shorter
    {
        uint8_t buffer[16];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream writeStream( buffer, 8 );
        int32_t current = 101;
        serialize_check( serialize::serialize_int_relative_internal( writeStream, 100, current ) );
        writeStream.Flush();
        serialize_check( writeStream.GetBitsProcessed() == 1 );
        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        int32_t value = 0;
        serialize_check( serialize::serialize_int_relative_internal( readStream, 100, value ) && value == 101 );
    }

    // every difference a writer emits round trips, and every one reads back from exactly the bytes written
    const int32_t differences[] = { 1, 2, 5, 6, 21, 22, 277, 278, 4373, 4374, 69909, 69910, 1000000 };
    for ( int i = 0; i < (int) ( sizeof( differences ) / sizeof( differences[0] ) ); i++ )
    {
        uint8_t buffer[16];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream writeStream( buffer, 8 );
        int32_t current = 1000 + differences[i];
        serialize_check( serialize::serialize_int_relative_internal( writeStream, 1000, current ) );
        writeStream.Flush();
        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        int32_t value = 0;
        serialize_check( serialize::serialize_int_relative_internal( readStream, 1000, value ) );
        serialize_check( value == current );
        serialize_check( readStream.SerializeEnd() );
    }
}

inline void test_int_relative_tiers()
{
    // STANDARD.md, "int_relative": each bounded tier holds exactly a power of two values, so its payload
    // wastes no bit. Every difference up to the first absolute one costs exactly its tier's width, on the
    // write and the measure, and round trips. One value too many in any tier costs that tier a bit
    // (format 2.0 did, in all five), and one too few moves its neighbour, so either goes red here.
    struct Tier { int32_t last; int bits; };
    const Tier tiers[] = { { 1, 1 }, { 5, 4 }, { 21, 7 }, { 277, 12 }, { 4373, 17 }, { 69909, 22 }, { 69910, 38 } };
    int tier = 0;
    int wrong = 0;
    for ( int32_t difference = 1; difference <= 69910; difference++ )
    {
        if ( difference > tiers[tier].last )
            tier++;
        uint8_t buffer[16];
        memset( buffer, 0, sizeof( buffer ) );
        const int32_t previous = 1000;
        int32_t current = previous + difference;
        serialize::WriteStream writeStream( buffer, 8 );
        if ( !serialize::serialize_int_relative_internal( writeStream, previous, current ) )
            wrong++;
        writeStream.Flush();
        serialize::MeasureStream measureStream;
        if ( !serialize::serialize_int_relative_internal( measureStream, previous, current ) )
            wrong++;
        if ( writeStream.GetBitsProcessed() != tiers[tier].bits || measureStream.GetBitsProcessed() != tiers[tier].bits )
            wrong++;
        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        int32_t value = 0;
        if ( !serialize::serialize_int_relative_internal( readStream, previous, value ) || value != current || !readStream.SerializeEnd() )
            wrong++;
    }
    serialize_check( wrong == 0 );
    serialize_check( tier == 6 );
}

inline void test_refusal_reasons()
{
    // STANDARD.md, "Refusal reasons": the closed list, spelled identically in every implementation
    serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_NONE ), "none" ) == 0 );
    serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_PAST_END ), "past_end" ) == 0 );
    serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_VALUE_OUT_OF_RANGE ), "value_out_of_range" ) == 0 );
    serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_NONZERO_PADDING ), "nonzero_padding" ) == 0 );
    serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_TRAILING_DATA ), "trailing_data" ) == 0 );
    serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_NON_FINITE_FLOAT ), "non_finite_float" ) == 0 );
    serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_INVALID_UTF8 ), "invalid_utf8" ) == 0 );
    serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_EMBEDDED_NUL ), "embedded_nul" ) == 0 );
    serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_NON_CANONICAL ), "non_canonical" ) == 0 );
    serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_REJECTED ), "rejected" ) == 0 );
    serialize_check( serialize::REFUSAL_NUM_REASONS == 10 );
    serialize_check( serialize::REFUSAL_NON_CANONICAL == 8 && serialize::REFUSAL_REJECTED == 9 );     // appended last: no existing value moved

    // each reason, reached by the rule that owns it, and the FIRST reason kept through the echoes
    uint8_t buffer[32];

    memset( buffer, 0, sizeof( buffer ) );
    {
        serialize::ReadStream stream( buffer, 1 );
        uint32_t value = 0;
        serialize_check( stream.SerializeBits( value, 9 ) == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_PAST_END );
    }
    {
        buffer[0] = 0x0F;
        serialize::ReadStream stream( buffer, 1 );
        int32_t value = 0;
        serialize_check( stream.SerializeInteger( value, 0, 9 ) == false );         // offset 15 of span 9
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        uint32_t later = 0;
        serialize_check( stream.SerializeBits( later, 8 ) == false );                // an echo of the first refusal
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    {
        buffer[0] = 0x81;                                   // bit 0 read, then an align over non-zero padding
        serialize::ReadStream stream( buffer, 1 );
        uint32_t value = 0;
        serialize_check( stream.SerializeBits( value, 1 ) );
        serialize_check( stream.SerializeAlign() == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_NONZERO_PADDING );
    }
    {
        buffer[0] = 0x00;
        serialize::ReadStream stream( buffer, 2 );
        serialize_check( stream.SerializeEnd() == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_TRAILING_DATA );
    }
    {
        serialize::ReadStream stream( buffer, 0 );
        serialize_check( stream.SerializeEnd() == true );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_NONE );
        stream.Initialize( buffer, 0 );
        uint32_t value = 0;
        serialize_check( stream.SerializeBits( value, 1 ) == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_PAST_END );
        stream.Initialize( buffer, 1 );                     // Initialize clears the reason with the latch
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_NONE );
        serialize_check( stream.SerializeBits( value, 1 ) == true );
    }
    // non_finite_float, invalid_utf8, embedded_nul and non_canonical are reached in
    // test_float_non_finite_refused, test_string_read_validation and test_int_relative_non_canonical
}

inline void test_wide_integers_exact()
{
    // STANDARD.md, "Wide integers are exact": 64 and 128 bit values are integers on the wire and
    // in every implementation, never a float. The edges where a double backed port breaks:
    // 2^53 - 1 is the last integer a double holds with its neighbours, 2^53 + 1 is the first it
    // cannot hold, 2^63 - 1 and 2^64 - 1 are the tops of the signed and unsigned widths.
    const uint64_t unsigned_edges[] = { 0x1FFFFFFFFFFFFFULL, 0x20000000000000ULL, 0x20000000000001ULL, 0x7FFFFFFFFFFFFFFFULL, 0x8000000000000000ULL, 0xFFFFFFFFFFFFFFFFULL };
    for ( int i = 0; i < (int) ( sizeof( unsigned_edges ) / sizeof( unsigned_edges[0] ) ); i++ )
    {
        uint8_t buffer[32];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream writeStream( buffer, 16 );
        uint32_t lo = uint32_t( unsigned_edges[i] ), hi = uint32_t( unsigned_edges[i] >> 32 );
        serialize_check( writeStream.SerializeBits( lo, 32 ) && writeStream.SerializeBits( hi, 32 ) );
        int64_t signed_value = int64_t( unsigned_edges[i] );
        serialize_check( writeStream.SerializeInteger64( signed_value, INT64_MIN, INT64_MAX ) );
        writeStream.Flush();

        // the bytes ARE the value, little endian: nothing a double rounding could survive
        for ( int b = 0; b < 8; b++ )
            serialize_check( buffer[b] == uint8_t( unsigned_edges[i] >> ( 8 * b ) ) );

        serialize::ReadStream readStream( buffer, 16 );
        uint32_t read_lo = 0, read_hi = 0;
        serialize_check( readStream.SerializeBits( read_lo, 32 ) && readStream.SerializeBits( read_hi, 32 ) );
        serialize_check( ( ( uint64_t( read_hi ) << 32 ) | read_lo ) == unsigned_edges[i] );
        int64_t read_signed = 0;
        serialize_check( readStream.SerializeInteger64( read_signed, INT64_MIN, INT64_MAX ) );
        serialize_check( read_signed == signed_value );
        serialize_check( readStream.SerializeEnd() );

#if !SERIALIZE_NO_FLOAT
        // REVERSED WITNESS: a reader that carried the value through a double reads something else
        // at 2^53 + 1, 2^63 - 1 and 2^64 - 1. The powers of two survive the trip, which is why the
        // edges come in threes: a vector at a power of two alone cannot fail a double backed port
        const double through_double = double( unsigned_edges[i] );
        const bool survives = through_double < 18446744073709551616.0 && uint64_t( through_double ) == unsigned_edges[i];
        serialize_check( survives == ( i == 0 || i == 1 || i == 4 ) );
#endif // !SERIALIZE_NO_FLOAT
    }

    // the 128 bit extremes, ranged and raw
    {
        const serialize::int128_t int128_min = serialize::int128_t( serialize::uint128_t( 1 ) << 127 );
        const serialize::int128_t int128_max = serialize::int128_t( ~( serialize::uint128_t( 1 ) << 127 ) );
        const serialize::int128_t values[] = { int128_min, int128_min + 1, serialize::int128_t( -1 ), serialize::int128_t( 0 ), int128_max - 1, int128_max };
        for ( int i = 0; i < (int) ( sizeof( values ) / sizeof( values[0] ) ); i++ )
        {
            uint8_t buffer[48];
            memset( buffer, 0, sizeof( buffer ) );
            serialize::WriteStream writeStream( buffer, 32 );
            serialize::int128_t value = values[i];
            serialize_check( writeStream.SerializeInteger128( value, int128_min, int128_max ) );
            writeStream.Flush();
            serialize::ReadStream readStream( buffer, 16 );
            serialize::int128_t read_value = 0;
            serialize_check( readStream.SerializeInteger128( read_value, int128_min, int128_max ) );
            serialize_check( read_value == values[i] );
            serialize_check( readStream.SerializeEnd() );
        }
    }
}

struct TestTerminalEmptyObject
{
    bool called;
    TestTerminalEmptyObject() : called( false ) {}

    template <typename Stream> bool Serialize( Stream & )
    {
        called = true;
        return true;
    }
};

struct TestTerminalCallbackRefusesObject
{
    bool called;
    TestTerminalCallbackRefusesObject() : called( false ) {}

    template <typename Stream> bool Serialize( Stream & )
    {
        called = true;
        return false;
    }
};

struct TestTerminalSwallowingObject
{
    int value;
    TestTerminalSwallowingObject() : value( -77 ) {}

    template <typename Stream> bool Serialize( Stream & stream )
    {
        (void) stream.SerializeInteger( value, 0, 10 );
        return true;
    }
};

struct TestTerminalByteObject
{
    uint32_t value;
    TestTerminalByteObject() : value( 0 ) {}

    template <typename Stream> bool Serialize( Stream & stream )
    {
        serialize_bits( stream, value, 8 );
        return true;
    }
};

template <typename Stream, typename Object> inline bool test_run_serialize_object( Stream & stream, Object & object )
{
    serialize_object( stream, object );
    return true;
}

template <typename Stream> inline bool test_run_degenerate_fixed( Stream & stream, int32_t & value )
{
    serialize_fixed( stream, value, 16, 16, 7, 7 );
    return true;
}

inline void test_read_stream_failure_is_terminal()
{
    uint8_t buffer[64 + 8] = { 0 };             // + 8: read buffer allocations extend 8 bytes past the data

    // a valid stream of known content: 8 bits of 0xAF, then a ranged int over [0,10]
    int writtenBytes = 0;
    {
        serialize::WriteStream writeStream( buffer, 64 );
        uint32_t marker = 0xAF;
        writeStream.SerializeBits( marker, 8 );
        writeStream.SerializeInteger( 7, 0, 10 );
        writeStream.Flush();
        writtenBytes = (int) writeStream.GetBytesProcessed();
    }

    // failure before any consumption: the first read runs past the end of an empty stream
    {
        serialize::ReadStream readStream( buffer, 0 );
        uint32_t value = 0xFFFFFFFF;
        serialize_check( readStream.SerializeBits( value, 8 ) == false );
        serialize_check( value == 0xFFFFFFFF );
        int after = -1;
        serialize_check( readStream.SerializeInteger( after, 5, 5 ) == false );      // a zero bit read, which needs no bits at all
        serialize_check( after == -1 );
    }

    // failure after partial consumption: the first read succeeds, the second runs past the end
    {
        serialize::ReadStream readStream( buffer, writtenBytes );
        uint32_t marker = 0;
        serialize_check( readStream.SerializeBits( marker, 8 ) == true );
        serialize_check( marker == 0xAF );
        uint32_t past_end = 0xFFFFFFFF;
        serialize_check( readStream.SerializeBits( past_end, 32 ) == false );
        serialize_check( past_end == 0xFFFFFFFF );
        uint32_t after = 0xFFFFFFFF;
        serialize_check( readStream.SerializeBits( after, 1 ) == false );            // one bit was still available before the failure
        serialize_check( after == 0xFFFFFFFF );
    }

    // failure on range headroom: 0xAF read as a ranged int over [0,10] is a value the range cannot hold
    {
        serialize::ReadStream readStream( buffer, writtenBytes );
        int out_of_range = -1;
        serialize_check( readStream.SerializeInteger( out_of_range, 0, 10 ) == false );
        serialize_check( out_of_range == -1 );
        int after = -1;
        serialize_check( readStream.SerializeInteger( after, 0, 255 ) == false );
        serialize_check( after == -1 );
    }

    // failure on alignment: the padding bits after the 0xAF marker are not zero
    {
        serialize::ReadStream readStream( buffer, writtenBytes );
        uint32_t bits = 0;
        serialize_check( readStream.SerializeBits( bits, 4 ) == true );              // leaves 4 non-zero padding bits, 0xA
        serialize_check( readStream.SerializeAlign() == false );
        uint32_t after = 0xFFFFFFFF;
        serialize_check( readStream.SerializeBits( after, 4 ) == false );
        serialize_check( after == 0xFFFFFFFF );
    }

    // failure on a malformed string: an interior NUL among the transmitted bytes
    {
        uint8_t stringBuffer[32 + 8] = { 0 };   // + 8: read buffer allocations extend 8 bytes past the data
        int stringBytes = 0;
        {
            serialize::WriteStream writeStream( stringBuffer, 32 );
            writeStream.SerializeInteger( 3, 0, 15 );                                // length 3, buffer_size 16
            const uint8_t payload[3] = { 'a', 0, 'b' };
            writeStream.SerializeBytes( payload, 3 );
            uint32_t trailing = 0x2A;
            writeStream.SerializeBits( trailing, 8 );
            writeStream.Flush();
            stringBytes = (int) writeStream.GetBytesProcessed();
        }

        serialize::ReadStream readStream( stringBuffer, stringBytes );
        char string[16] = { 0 };
        serialize_check( serialize::serialize_string_internal( readStream, string, 16 ) == false );
        uint32_t after = 0xFFFFFFFF;
        serialize_check( readStream.SerializeBits( after, 8 ) == false );             // the trailing byte is still in the stream
        serialize_check( after == 0xFFFFFFFF );
    }

    // failure on int_relative: a reconstruction past the top of the domain
    {
        uint8_t relativeBuffer[8 + 8] = { 0 };  // + 8: read buffer allocations extend 8 bytes past the data
        {
            serialize::WriteStream writeStream( relativeBuffer, 8 );
            uint32_t one_bit_tier = 1;
            writeStream.SerializeBits( one_bit_tier, 1 );
            uint32_t trailing = 0x2A;
            writeStream.SerializeBits( trailing, 8 );
            writeStream.Flush();
        }

        serialize::ReadStream readStream( relativeBuffer, 8 );
        int previous = INT32_MAX;
        int current = -1;
        serialize_check( serialize::serialize_int_relative_internal( readStream, previous, current ) == false );
        serialize_check( current == -1 );
        uint32_t after = 0xFFFFFFFF;
        serialize_check( readStream.SerializeBits( after, 8 ) == false );             // the trailing byte is still in the stream
        serialize_check( after == 0xFFFFFFFF );
    }

    // re-initialization is what clears the latch: the same stream object reads cleanly afterwards
    {
        serialize::ReadStream readStream( buffer, 0 );
        uint32_t value = 0;
        serialize_check( readStream.SerializeBits( value, 8 ) == false );
        readStream.Initialize( buffer, writtenBytes );
        serialize_check( readStream.SerializeBits( value, 8 ) == true );
        serialize_check( value == 0xAF );
    }

    // prior failure before serialize_object: a failed stream refuses serialize_object without invoking Serialize
    {
        serialize::ReadStream readStream( buffer, writtenBytes );
        int out_of_range = -1;
        serialize_check( readStream.SerializeInteger( out_of_range, 0, 10 ) == false );
        serialize_check( out_of_range == -1 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        const int64_t bitsAfterFailure = readStream.GetBitsProcessed();

        TestTerminalEmptyObject emptyObj;
        serialize_check( test_run_serialize_object( readStream, emptyObj ) == false );
        serialize_check( emptyObj.called == false );
        serialize_check( readStream.GetBitsProcessed() == bitsAfterFailure );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }

    // callback-only refusal in serialize_object latches the stream with REFUSAL_REJECTED
    {
        serialize::ReadStream readStream( buffer, writtenBytes );
        uint32_t leading = 0;
        serialize_check( readStream.SerializeBits( leading, 4 ) == true );
        serialize_check( leading == 0x0F );

        TestTerminalCallbackRefusesObject refusingObj;
        serialize_check( test_run_serialize_object( readStream, refusingObj ) == false );
        serialize_check( refusingObj.called == true );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_REJECTED );    // 2.1: the caller's refusal has its own reason
        const int64_t poisonedBits = readStream.GetBitsProcessed();

        TestTerminalEmptyObject postEmpty;
        serialize_check( test_run_serialize_object( readStream, postEmpty ) == false );
        serialize_check( postEmpty.called == false );

        int zeroBitInt = -99;
        serialize_check( readStream.SerializeInteger( zeroBitInt, 5, 5 ) == false );
        serialize_check( zeroBitInt == -99 );

        int32_t zeroBitFixed = -123;
        serialize_check( test_run_degenerate_fixed( readStream, zeroBitFixed ) == false );
        serialize_check( zeroBitFixed == -123 );

        uint32_t afterBits = 0xFFFFFFFF;
        serialize_check( readStream.SerializeBits( afterBits, 4 ) == false );
        serialize_check( afterBits == 0xFFFFFFFF );

        serialize_check( readStream.SerializeAlign() == false );
        serialize_check( readStream.SerializeEnd() == false );
        serialize_check( readStream.GetBitsProcessed() == poisonedBits );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_REJECTED );    // the echoes keep the first reason

        // Initialize and InitializePadded clear the callback-only object latch
        readStream.Initialize( buffer, writtenBytes );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_NONE );
        TestTerminalByteObject byteObj;
        serialize_check( test_run_serialize_object( readStream, byteObj ) == true );
        serialize_check( byteObj.value == 0xAF );

        TestTerminalCallbackRefusesObject refusingAgain;
        serialize_check( test_run_serialize_object( readStream, refusingAgain ) == false );
        uint8_t paddedStorage[64 + 8] = { 0 };
        serialize_check( readStream.InitializePadded( paddedStorage, sizeof( paddedStorage ), buffer, writtenBytes ) );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_NONE );
        TestTerminalByteObject paddedByteObj;
        serialize_check( test_run_serialize_object( readStream, paddedByteObj ) == true );
        serialize_check( paddedByteObj.value == 0xAF );
    }

    // inner primitive failure inside serialize_object where callback returns true still fails and preserves refusal
    {
        serialize::ReadStream readStream( buffer, writtenBytes );
        TestTerminalSwallowingObject swallowingObj;
        serialize_check( test_run_serialize_object( readStream, swallowingObj ) == false );
        serialize_check( swallowingObj.value == -77 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );

        TestTerminalEmptyObject postEmpty;
        serialize_check( test_run_serialize_object( readStream, postEmpty ) == false );
        serialize_check( postEmpty.called == false );
        int zeroBitInt = -99;
        serialize_check( readStream.SerializeInteger( zeroBitInt, 5, 5 ) == false );
        serialize_check( zeroBitInt == -99 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }

    // healthy empty object at exact end of stream succeeds without latching
    {
        uint8_t oneByte[1 + 8] = { 0x5A, 0, 0, 0, 0, 0, 0, 0, 0 };
        serialize::ReadStream readStream( oneByte, 1 );
        uint32_t v = 0;
        serialize_check( readStream.SerializeBits( v, 8 ) == true );
        serialize_check( v == 0x5A );

        TestTerminalEmptyObject exactEndEmpty;
        serialize_check( test_run_serialize_object( readStream, exactEndEmpty ) == true );
        serialize_check( exactEndEmpty.called == true );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_NONE );
        serialize_check( readStream.SerializeEnd() == true );
    }
}

// STANDARD.md, "Refusal reasons", the rejected rule: the caller's own refusal, and the latch
// tla/ReadStreamLatch.tla models. These types drive serialize_reject through the public macro.

struct TestRejectAfterFourBits
{
    uint32_t value;
    TestRejectAfterFourBits() : value( 0 ) {}

    template <typename Stream> bool Serialize( Stream & stream )
    {
        serialize_bits( stream, value, 4 );
        if ( value != 0 )                       // the caller's validation: only zero is a value it knows
        {
            serialize_reject( stream );
        }
        return true;
    }
};

struct TestRejectAfterRefusal
{
    int value;
    int rejected;                               // an int rather than a bool, so the struct has no padding
    TestRejectAfterRefusal() : value( -77 ), rejected( 0 ) {}

    template <typename Stream> bool Serialize( Stream & stream )
    {
        (void) stream.SerializeInteger( value, 0, 10 );     // refuses, and the callback carries on regardless
        rejected = 1;
        serialize_reject( stream );
    }
};

template <typename Stream> inline bool test_run_reject( Stream & stream )
{
    serialize_reject( stream );
}

inline void test_serialize_reject()
{
    uint8_t buffer[8 + 8] = { 0x5F, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };   // low nibble 0xF, high nibble 0x5

    // reject on a read stream: the stream fails with rejected, after accepting well formed bytes
    {
        serialize::ReadStream readStream( buffer, 1 );
        TestRejectAfterFourBits object;
        serialize_check( object.Serialize( readStream ) == false );
        serialize_check( object.value == 0x0F );                                  // the bytes were well formed
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_REJECTED );
        serialize_check( strcmp( serialize::refusal_name( readStream.GetRefusal() ), "rejected" ) == 0 );
        serialize_check( serialize::serialize_stream_failed( readStream ) );

        // terminal: every later read refuses, zero bit reads and objects included, consuming nothing
        const int64_t bits = readStream.GetBitsProcessed();
        uint32_t after = 0xFFFFFFFF;
        serialize_check( readStream.SerializeBits( after, 4 ) == false );          // four readable bits remain
        serialize_check( after == 0xFFFFFFFF );
        int zeroBit = -99;
        serialize_check( readStream.SerializeInteger( zeroBit, 5, 5 ) == false );
        serialize_check( zeroBit == -99 );
        TestTerminalEmptyObject empty;
        serialize_check( test_run_serialize_object( readStream, empty ) == false );
        serialize_check( empty.called == false );
        serialize_check( readStream.SerializeEnd() == false );
        serialize_check( readStream.GetBitsProcessed() == bits );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_REJECTED );

        // rejecting again on the failed stream changes nothing
        serialize_check( test_run_reject( readStream ) == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_REJECTED );

        // Initialize clears it, and the same stream reads cleanly
        readStream.Initialize( buffer, 1 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_NONE );
        serialize_check( readStream.SerializeBits( after, 8 ) == true );
        serialize_check( after == 0x5F );
    }

    // the accepted case: the caller's validation passes and nothing latches
    {
        uint8_t zero[1 + 8] = { 0 };
        serialize::ReadStream readStream( zero, 1 );
        TestRejectAfterFourBits object;
        serialize_check( object.Serialize( readStream ) == true );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_NONE );
        serialize_check( readStream.SerializeEnd() == true );
    }

    // reject at the exact end of the stream still records rejected: nothing past the end was read
    {
        serialize::ReadStream readStream( buffer, 0 );
        serialize_check( test_run_reject( readStream ) == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_REJECTED );
    }

    // the object mapping: a nested object that rejects, and one that returns false on its own, both
    // latch rejected, and the stream is terminal after either
    {
        serialize::ReadStream readStream( buffer, 1 );
        TestRejectAfterFourBits object;
        serialize_check( test_run_serialize_object( readStream, object ) == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_REJECTED );
        uint32_t after = 0xFFFFFFFF;
        serialize_check( readStream.SerializeBits( after, 4 ) == false );
        serialize_check( after == 0xFFFFFFFF );
    }
    {
        serialize::ReadStream readStream( buffer, 1 );
        TestTerminalCallbackRefusesObject object;
        serialize_check( test_run_serialize_object( readStream, object ) == false );
        serialize_check( object.called == true );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_REJECTED );
        TestTerminalEmptyObject empty;
        serialize_check( test_run_serialize_object( readStream, empty ) == false );
        serialize_check( empty.called == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_REJECTED );
    }

    // first wins: a primitive refused inside the callback, which then rejects and returns false.
    // The wire's reason is kept, both at the reject and at the object's latch
    {
        serialize::ReadStream readStream( buffer, 1 );                            // 0x5F: offset 15 of span 10
        TestRejectAfterRefusal object;
        serialize_check( test_run_serialize_object( readStream, object ) == false );
        serialize_check( object.rejected == 1 );
        serialize_check( object.value == -77 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }

    // first wins at the top level: a wire refusal, then reject
    {
        serialize::ReadStream readStream( buffer, 1 );
        uint32_t wide = 0;
        serialize_check( readStream.SerializeBits( wide, 16 ) == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_PAST_END );
        serialize_check( test_run_reject( readStream ) == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_PAST_END );
    }

    // first wins the other way: reject, then a read that would have refused for its own reason
    {
        serialize::ReadStream readStream( buffer, 1 );
        serialize_check( test_run_reject( readStream ) == false );
        uint32_t wide = 0;
        serialize_check( readStream.SerializeBits( wide, 16 ) == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_REJECTED );
    }

    // the write and measure assert paths live in asserts.cpp, which defines serialize_assert so
    // the assertion firing is observable rather than a process death
}

// IMPLEMENTING.md's uniform rules, the ones this header can prove without observing an assertion
// (asserts.cpp proves U5, U9 and U10 there)

template <typename Stream> inline bool test_run_string( Stream & stream, char * string, int buffer_size )
{
    serialize_string( stream, string, buffer_size );
    return true;
}

template <typename Stream> inline bool test_run_int( Stream & stream, int32_t & value, int64_t min, int64_t max )
{
    serialize_int( stream, value, min, max );
    return true;
}

template <typename Stream> inline bool test_run_int64_unsigned_bounds( Stream & stream, int64_t & value, uint64_t min, uint64_t max )
{
    serialize_int64( stream, value, min, max );
    return true;
}

template <typename Stream> inline bool test_run_read_int64_unsigned_bounds( Stream & stream, int64_t & value, uint64_t min, uint64_t max )
{
    read_int64( stream, value, min, max );
    return true;
}

#if defined(__SIZEOF_INT128__)
template <typename Stream> inline bool test_run_int128_unsigned_bounds( Stream & stream, serialize::int128_t & value, serialize::uint128_t min, serialize::uint128_t max )
{
    serialize_int128( stream, value, min, max );
    return true;
}

template <typename Stream> inline bool test_run_read_int128_unsigned_bounds( Stream & stream, serialize::int128_t & value, serialize::uint128_t min, serialize::uint128_t max )
{
    read_int128( stream, value, min, max );
    return true;
}

#endif // #if defined(__SIZEOF_INT128__)
template <typename Stream> inline bool test_run_bits( Stream & stream, uint64_t & value, int bits )
{
    serialize_bits( stream, value, bits );
    return true;
}

template <typename Stream, typename T> inline bool test_run_serialize_int_dest( Stream & stream, T & value )
{
    serialize_int( stream, value, 0, 1000 );
    return true;
}

template <typename Stream, typename T> inline bool test_run_serialize_int_signed_dest( Stream & stream, T & value )
{
    serialize_int( stream, value, -5, 5 );
    return true;
}

template <typename Stream, typename T> inline bool test_run_read_int_dest( Stream & stream, T & value )
{
    read_int( stream, value, 0, 1000 );
    return true;
}

template <typename Stream, typename T> inline bool test_run_serialize_int64_dest( Stream & stream, T & value )
{
    serialize_int64( stream, value, 0, 5000000000LL );
    return true;
}

template <typename Stream, typename T> inline bool test_run_read_int64_dest( Stream & stream, T & value )
{
    read_int64( stream, value, 0, 5000000000LL );
    return true;
}

template <typename Stream, typename T> inline bool test_run_serialize_int128_dest( Stream & stream, T & value )
{
    serialize_int128( stream, value, serialize::int128_t( 0 ), serialize::int128_t( 1 ) << 63 );
    return true;
}

template <typename Stream, typename T> inline bool test_run_read_int128_dest( Stream & stream, T & value )
{
    read_int128( stream, value, serialize::int128_t( 0 ), serialize::int128_t( 1 ) << 63 );
    return true;
}

template <typename Stream, typename T> inline bool test_run_serialize_bits_dest( Stream & stream, T & value, int bits )
{
    serialize_bits( stream, value, bits );
    return true;
}

template <typename Stream, typename T> inline bool test_run_read_bits_dest( Stream & stream, T & value, int bits )
{
    read_bits( stream, value, bits );
    return true;
}

template <typename Stream> inline bool test_run_end( Stream & stream )
{
    serialize_end( stream );
    return true;
}

// U15 (2.1.1): serialize_copy_string keeps the longest prefix before the first NUL that fits
// dest_size - 1 bytes and does not end inside a UTF-8 sequence, and zeroes the rest of dest.
inline void test_copy_string()
{
    char dest[8];

    // fits: copied whole, the rest zeroed
    memset( dest, 'Z', sizeof( dest ) );
    serialize_copy_string( dest, "abc", sizeof( dest ) );
    serialize_check( memcmp( dest, "abc\0\0\0\0\0", 8 ) == 0 );

    // stops at the first NUL
    memset( dest, 'Z', sizeof( dest ) );
    serialize_copy_string( dest, "a\0bc", sizeof( dest ) );
    serialize_check( memcmp( dest, "a\0\0\0\0\0\0\0", 8 ) == 0 );

    // ASCII cut at dest_size - 1 bytes, the rest zeroed
    memset( dest, 'Z', sizeof( dest ) );
    serialize_copy_string( dest, "abcdefghij", 4 );
    serialize_check( memcmp( dest, "abc\0\0\0\0\0", 4 ) == 0 );

    // "\xC3\xA9" is e-acute: a cut after its lead byte backs off to before it
    memset( dest, 'Z', sizeof( dest ) );
    serialize_copy_string( dest, "\xC3\xA9\xC3\xA9", 4 );
    serialize_check( memcmp( dest, "\xC3\xA9\0\0", 4 ) == 0 );

    // a cut landing exactly between two characters (the first byte left out is a lead byte) keeps the first
    serialize_copy_string( dest, "\xC3\xA9\xC3\xA9", 3 );
    serialize_check( strcmp( dest, "\xC3\xA9" ) == 0 );

    // a four byte sequence cut after one, two or three of its bytes backs off whole
    serialize_copy_string( dest, "a\xF0\x9F\x98\x80", 3 );
    serialize_check( strcmp( dest, "a" ) == 0 );
    serialize_copy_string( dest, "a\xF0\x9F\x98\x80", 4 );
    serialize_check( strcmp( dest, "a" ) == 0 );
    serialize_copy_string( dest, "a\xF0\x9F\x98\x80", 5 );
    serialize_check( strcmp( dest, "a" ) == 0 );
    serialize_copy_string( dest, "a\xF0\x9F\x98\x80", 6 );
    serialize_check( strcmp( dest, "a\xF0\x9F\x98\x80" ) == 0 );

    // the rule is on bytes, so it is defined for text that is not UTF-8: back off while
    // the first byte left out is a continuation byte
    serialize_copy_string( dest, "ab\x80\x80", 4 );
    serialize_check( strcmp( dest, "a" ) == 0 );
    serialize_copy_string( dest, "\xC3\xA9\xA9\xA9", 4 );
    serialize_check( dest[0] == '\0' );

    // dest_size 1 holds only the terminator
    serialize_copy_string( dest, "abc", 1 );
    serialize_check( dest[0] == '\0' );

    // the result is what serialize_string with buffer_size = dest_size accepts
    {
        char text[4];
        serialize_copy_string( text, "x\xE2\x82\xAC", sizeof( text ) );
        serialize_check( strcmp( text, "x" ) == 0 );
        serialize_check( strlen( text ) < sizeof( text ) );
        serialize_check( serialize::serialize_string_is_valid_utf8( text, int( strlen( text ) ) ) );
    }
}

inline void test_uniform_rules()
{
    uint8_t buffer[16 + 8];
    memset( buffer, 0, sizeof( buffer ) );

    // U7: a reader never traps. A string buffer below 1 is caller misuse on read, and refuses as
    // value_out_of_range in every build, Debug included, where it used to reach an assertion
    {
        serialize::ReadStream stream( buffer, 16 );
        char string[1] = { 'x' };
        serialize_check( test_run_string( stream, string, 0 ) == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize_check( string[0] == 'x' );
        uint32_t after = 0;
        serialize_check( stream.SerializeBits( after, 8 ) == false );          // terminal
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    {
        serialize::ReadStream stream( buffer, 16 );
        char string[1] = { 'x' };
        serialize_check( test_run_string( stream, string, -5 ) == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    // U7: the failure state first. On a failed stream the misuse refuses and keeps the first reason
    {
        serialize::ReadStream stream( buffer, 1 );
        uint32_t wide = 0;
        serialize_check( stream.SerializeBits( wide, 16 ) == false );
        char string[1] = { 'x' };
        serialize_check( test_run_string( stream, string, 0 ) == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_PAST_END );
    }
    // U7: a negative byte count on read refuses as value_out_of_range
    {
        serialize::ReadStream stream( buffer, 16 );
        uint8_t data[4] = { 0 };
        serialize_check( serialize::serialize_bytes_internal( stream, data, -1 ) == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }

    // U7: the reference audit's string reproducer (audit/string_bufsize0.cpp). A 32 bit length of 40
    // and forty bytes behind it, read with buffer_size 0: before 2.1 the length field's range became
    // [0,-1] in release, the wire chose the length and the payload was copied past a one byte buffer
    {
        uint8_t packet[4 + 40 + 8];
        memset( packet, 0, sizeof( packet ) );
        packet[0] = 40;
        memset( packet + 4, 'A', 40 );
        char guarded[16];
        memset( guarded, 'z', sizeof( guarded ) );
        serialize::ReadStream stream( packet, 44 );
        serialize_check( test_run_string( stream, guarded, 0 ) == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        for ( int i = 0; i < 16; i++ )
            serialize_check( guarded[i] == 'z' );
    }

    // U7: the reference audit's read misuse reproducer (audit/read_misuse.cpp). A negative byte count
    // refused, but reported none; a ranged read with min > max accepted a value outside [min, max]
    {
        uint8_t packet[16] = { 0xFF, 0xFF, 0xFF, 0x7F, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        serialize::ReadStream negative( packet, -1 );
        serialize_check( negative.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        uint32_t bits = 0x12345678;
        serialize_check( negative.SerializeBits( bits, 8 ) == false );
        serialize_check( bits == 0x12345678 );
        serialize_check( negative.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        negative.Initialize( packet, -8 );
        serialize_check( negative.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );

        serialize::ReadStream inverted( packet, 4 );
        int32_t value = -99;
        serialize_check( inverted.SerializeInteger( value, 10, 5 ) == false );
        serialize_check( value == -99 );
        serialize_check( inverted.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );

        serialize::ReadStream inverted64( packet, 4 );
        int64_t value64 = -99;
        serialize_check( inverted64.SerializeInteger64( value64, 10, 5 ) == false );
        serialize_check( value64 == -99 );
        serialize_check( inverted64.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );

        serialize::ReadStream inverted128( packet, 4 );
        serialize::int128_t value128 = -99;
        serialize_check( inverted128.SerializeInteger128( value128, 10, 5 ) == false );
        serialize_check( value128 == serialize::int128_t( -99 ) );
        serialize_check( inverted128.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );

        // through the macros, and with int bounds outside int32 (U5 on read is U7: a refusal)
        serialize::ReadStream macroInverted( packet, 4 );
        int32_t macroValue = -99;
        serialize_check( test_run_int( macroInverted, macroValue, 10, 5 ) == false );
        serialize_check( macroValue == -99 );
        serialize_check( macroInverted.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream macroWide( packet, 4 );
        serialize_check( test_run_int( macroWide, macroValue, 0, int64_t( 4294967301LL ) ) == false );
        serialize_check( macroWide.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );

        // a failed stream keeps its first reason through the misuse
        serialize::ReadStream failed( packet, 1 );
        uint32_t wide = 0;
        serialize_check( failed.SerializeBits( wide, 16 ) == false );
        serialize_check( failed.SerializeInteger( value, 10, 5 ) == false );
        serialize_check( failed.GetRefusal() == serialize::REFUSAL_PAST_END );
    }

    // U7 and U16: an int_relative previous outside its domain is a bad declaration on read, judged on
    // the caller's value as passed. Before 2.1 it was only debug asserted, and a release read went on
    // to decode against it
    {
        uint8_t packet[16] = { 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };     // the one bit tier: current = previous + 1
        int64_t current = -99;
        serialize::ReadStream negative( packet, 1 );
        serialize_check( serialize::serialize_int_relative_internal( negative, int64_t( -1 ), current ) == false );
        serialize_check( current == -99 );
        serialize_check( negative.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream above( packet, 1 );
        serialize_check( serialize::serialize_int_relative_internal( above, int64_t( 2147483648LL ), current ) == false );
        serialize_check( above.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream wide( packet, 1 );
        serialize_check( serialize::serialize_int_relative_internal( wide, int64_t( 4294967301LL ), current ) == false );   // 2^32 + 5, never narrowed to 5
        serialize_check( wide.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream good( packet, 1 );
        serialize_check( serialize::serialize_int_relative_internal( good, int64_t( 4 ), current ) == true );
        serialize_check( current == 5 );
    }

    // U16: int64 and int128 bounds that arrive as wider unsigned values and do not fit. Before 2.1 an
    // unsigned 2^64 - 1 min converted to -1, so [2^64 - 1, 0] read as [-1, 0] and accepted a value
    {
        uint8_t packet[16] = { 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        const uint64_t all_ones = ~uint64_t( 0 );
        serialize::ReadStream stream64( packet, 1 );
        int64_t value64 = -99;
        serialize_check( test_run_int64_unsigned_bounds( stream64, value64, all_ones, uint64_t( 0 ) ) == false );
        serialize_check( value64 == -99 );
        serialize_check( stream64.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream read64( packet, 1 );
        serialize_check( test_run_read_int64_unsigned_bounds( read64, value64, all_ones, uint64_t( 0 ) ) == false );
        serialize_check( read64.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream fits64( packet, 1 );
        serialize_check( test_run_int64_unsigned_bounds( fits64, value64, uint64_t( 0 ), uint64_t( 1 ) ) == true );
        serialize_check( value64 == 1 );

#if defined(__SIZEOF_INT128__)       // the emulated int128 has no conversion from an unsigned bound, so the misuse cannot compile there
        serialize::ReadStream stream128( packet, 1 );
        serialize::int128_t value128 = -99;
        serialize_check( test_run_int128_unsigned_bounds( stream128, value128, ~serialize::uint128_t( 0 ), serialize::uint128_t( 0 ) ) == false );
        serialize_check( value128 == serialize::int128_t( -99 ) );
        serialize_check( stream128.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream read128( packet, 1 );
        serialize_check( test_run_read_int128_unsigned_bounds( read128, value128, ~serialize::uint128_t( 0 ), serialize::uint128_t( 0 ) ) == false );
        serialize_check( read128.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
#endif // #if defined(__SIZEOF_INT128__)
    }

    // U16: a bad bit count refuses on read before any bits move, through the method and the macro
    {
        uint8_t packet[16] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0 };
        serialize::ReadStream zero( packet, 9 );
        uint32_t value = 7;
        serialize_check( zero.SerializeBits( value, 0 ) == false );
        serialize_check( value == 7 );
        serialize_check( zero.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream wideMethod( packet, 9 );
        serialize_check( wideMethod.SerializeBits( value, 33 ) == false );
        serialize_check( wideMethod.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream wideMacro( packet, 9 );
        uint64_t value64 = 7;
        serialize_check( test_run_bits( wideMacro, value64, 65 ) == false );
        serialize_check( value64 == 7 );
        serialize_check( wideMacro.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }

#if !SERIALIZE_NO_FLOAT
    // U16: compressed_float precomputed constants that are not what the params derive refuse on read.
    // 11 bits for max_integer_value 1000 (which derives 10) would read a field of the wrong width
    {
        uint8_t packet[16] = { 0 };
        serialize::ReadStream stream( packet, 8 );
        float value = 3.0f;
        serialize_check( serialize::serialize_compressed_float_precomputed_internal( stream, value, 1000, 11, 10.0f, 0.0f ) == false );
        serialize_check( value == 3.0f );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream badDelta( packet, 8 );
        serialize_check( serialize::serialize_compressed_float_precomputed_internal( badDelta, value, 1000, 10, -10.0f, 0.0f ) == false );
        serialize_check( badDelta.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream tooMany( packet, 8 );                                  // above 4294967040, the params' clamp
        serialize_check( serialize::serialize_compressed_float_precomputed_internal( tooMany, value, 4294967295u, 32, 10.0f, 0.0f ) == false );
        serialize_check( tooMany.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream consistent( packet, 8 );
        serialize_check( serialize::serialize_compressed_float_precomputed_internal( consistent, value, 1000, 10, 10.0f, 0.0f ) == true );
    }

    // U7 and U16: a per-call compressed_float declaration that is not conforming refuses on read before
    // any bits move. Before 2.1.2 the read reached serialize_compressed_float_params' assertions: this
    // test aborted in a checked build, and in release a res <= 0 read wrong data. Empty streams, so a
    // read that moved a bit first would report past_end
    {
        uint8_t packet[16] = { 0 };
        const float bad[][3] = { { 1.0f, 1.0f, 0.1f }, { 2.0f, 1.0f, 0.1f }, { 0.0f, 10.0f, 0.0f }, { 0.0f, 10.0f, -0.01f },
                                 { -3.0e38f, 3.0e38f, 1.0f }, { 0.0f, 1.0e30f, 1.0e-30f } };
        for ( int i = 0; i < int( sizeof( bad ) / sizeof( bad[0] ) ); i++ )
        {
            serialize::ReadStream stream( packet, 0 );
            float value = 3.0f;
            serialize_check( serialize::serialize_compressed_float_internal( stream, value, bad[i][0], bad[i][1], bad[i][2] ) == false );
            serialize_check( value == 3.0f );
            serialize_check( stream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        }
    }
#endif // !SERIALIZE_NO_FLOAT

    // U14: a refusal with no reason, or one outside the closed list, records rejected on a read stream.
    // Before this, a release build recorded none, and the next read relabelled the refusal past_end
    {
        uint8_t packet[16] = { 0xAB, 0xCD, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        serialize::ReadStream none( packet, 2 );
        serialize_check( serialize::serialize_fail( none, serialize::REFUSAL_NONE ) == false );
        serialize_check( none.GetRefusal() == serialize::REFUSAL_REJECTED );
        uint32_t after = 0xFFFFFFFF;
        serialize_check( none.SerializeBits( after, 8 ) == false );
        serialize_check( after == 0xFFFFFFFF );
        serialize_check( none.GetRefusal() == serialize::REFUSAL_REJECTED );    // not relabelled past_end

        serialize::ReadStream count( packet, 2 );
        serialize_check( serialize::serialize_fail( count, serialize::REFUSAL_NUM_REASONS ) == false );
        serialize_check( count.GetRefusal() == serialize::REFUSAL_REJECTED );

        serialize::ReadStream outside( packet, 2 );
        serialize_check( serialize::serialize_fail( outside, serialize::Refusal( 15 ) ) == false );
        serialize_check( outside.GetRefusal() == serialize::REFUSAL_REJECTED );

        // the first reason still wins over it
        serialize::ReadStream first( packet, 1 );
        uint32_t wide = 0;
        serialize_check( first.SerializeBits( wide, 16 ) == false );
        serialize_check( serialize::serialize_fail( first, serialize::REFUSAL_NONE ) == false );
        serialize_check( first.GetRefusal() == serialize::REFUSAL_PAST_END );
    }

    // U12: end on a write or measure stream is a no-op returning true
    {
        uint8_t written[16];
        serialize::WriteStream writeStream( written, 16 );
        uint32_t value = 5;
        serialize_check( writeStream.SerializeBits( value, 3 ) );
        serialize_check( test_run_end( writeStream ) == true );
        serialize_check( writeStream.GetBitsProcessed() == 3 );
        serialize::MeasureStream measureStream;
        serialize_check( measureStream.SerializeBits( value, 3 ) );
        serialize_check( test_run_end( measureStream ) == true );
        serialize_check( measureStream.GetBitsProcessed() == 3 );
    }

    // U14: serialize_fail on a write or measure stream returns false, records nothing and never
    // asserts; the family spellings, "none" for no refusal
    {
        uint8_t written[16];
        serialize::WriteStream writeStream( written, 16 );
        serialize_check( serialize::serialize_fail( writeStream, serialize::REFUSAL_PAST_END ) == false );
        serialize_check( serialize::serialize_stream_failed( writeStream ) == false );
        serialize::MeasureStream measureStream;
        serialize_check( serialize::serialize_fail( measureStream, serialize::REFUSAL_REJECTED ) == false );
        serialize_check( serialize::serialize_stream_failed( measureStream ) == false );
        serialize_check( strcmp( serialize::refusal_name( serialize::REFUSAL_NONE ), "none" ) == 0 );
    }

    // U10 helper: the whole operation's room, the align counted from where the field leaves the index
    {
        uint8_t written[8];
        serialize::WriteStream writeStream( written, 8 );                    // 64 bits
        serialize_check( serialize::serialize_write_has_room( writeStream, 3, 7 ) == true );    // 3 + 5 + 56
        serialize_check( serialize::serialize_write_has_room( writeStream, 3, 8 ) == false );   // 3 + 5 + 64
        uint32_t value = 1;
        serialize_check( writeStream.SerializeBits( value, 1 ) );
        serialize_check( serialize::serialize_write_has_room( writeStream, 0, 7 ) == true );    // 1 + 7 + 56
        serialize_check( serialize::serialize_write_has_room( writeStream, 8, 7 ) == false );   // 1 + 8 + 7 + 56
        serialize::MeasureStream measureStream;
        serialize_check( serialize::serialize_write_has_room( measureStream, 1000, 1000000 ) == true );
    }
}

inline void test_ranged_read_destination_fit()
{
    // a value that fits the destination reads normally
    {
        uint8_t buffer[32 + 8] = { 0 };
        {
            serialize::WriteStream writeStream( buffer, 32 );
            int32_t wide = 42;
            writeStream.SerializeInteger( wide, 0, 1000 );
            writeStream.Flush();
        }
        serialize::ReadStream readStream( buffer, 32 );
        uint8_t value = 7;
        serialize_check( test_run_serialize_int_dest( readStream, value ) == true );
        serialize_check( value == 42 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_NONE );
    }
    {
        uint8_t buffer[32 + 8] = { 0 };
        {
            serialize::WriteStream writeStream( buffer, 32 );
            int32_t wide = 300;
            writeStream.SerializeInteger( wide, 0, 1000 );
            writeStream.Flush();
        }
        serialize::ReadStream streamA( buffer, 32 );
        uint8_t valueA = 77;
        serialize_check( test_run_serialize_int_dest( streamA, valueA ) == false );
        serialize_check( valueA == 77 );
        serialize_check( streamA.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream streamB( buffer, 32 );
        uint8_t valueB = 77;
        serialize_check( test_run_read_int_dest( streamB, valueB ) == false );
        serialize_check( valueB == 77 );
        serialize_check( streamB.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    {
        uint8_t buffer[32 + 8] = { 0 };
        {
            serialize::WriteStream writeStream( buffer, 32 );
            int64_t wide = 5000000000LL;
            writeStream.SerializeInteger64( wide, 0, 5000000000LL );
            writeStream.Flush();
        }
        serialize::ReadStream streamA( buffer, 32 );
        uint32_t valueA = 77;
        serialize_check( test_run_serialize_int64_dest( streamA, valueA ) == false );
        serialize_check( valueA == 77 );
        serialize_check( streamA.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream streamB( buffer, 32 );
        uint32_t valueB = 77;
        serialize_check( test_run_read_int64_dest( streamB, valueB ) == false );
        serialize_check( valueB == 77 );
        serialize_check( streamB.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    {
        uint8_t buffer[32 + 8] = { 0 };
        {
            serialize::WriteStream writeStream( buffer, 32 );
            serialize::int128_t wide = serialize::int128_t( 1 ) << 63;
            writeStream.SerializeInteger128( wide, serialize::int128_t( 0 ), serialize::int128_t( 1 ) << 63 );
            writeStream.Flush();
        }
        serialize::ReadStream streamA( buffer, 32 );
        int64_t valueA = 77;
        serialize_check( test_run_serialize_int128_dest( streamA, valueA ) == false );
        serialize_check( valueA == 77 );
        serialize_check( streamA.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream streamB( buffer, 32 );
        int64_t valueB = 77;
        serialize_check( test_run_read_int128_dest( streamB, valueB ) == false );
        serialize_check( valueB == 77 );
        serialize_check( streamB.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    {
        uint8_t buffer[32 + 8] = { 0 };
        {
            serialize::WriteStream writeStream( buffer, 32 );
            uint64_t wide = 300;
            serialize_check( test_run_bits( writeStream, wide, 16 ) == true );
            writeStream.Flush();
        }
        serialize::ReadStream streamA( buffer, 32 );
        uint8_t valueA = 77;
        serialize_check( test_run_serialize_bits_dest( streamA, valueA, 16 ) == false );
        serialize_check( valueA == 77 );
        serialize_check( streamA.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream streamB( buffer, 32 );
        uint8_t valueB = 77;
        serialize_check( test_run_read_bits_dest( streamB, valueB, 16 ) == false );
        serialize_check( valueB == 77 );
        serialize_check( streamB.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    {
        uint8_t buffer[32 + 8] = { 0 };
        {
            serialize::WriteStream writeStream( buffer, 32 );
            uint64_t wide = uint64_t( 0x123456789ULL );
            serialize_check( test_run_bits( writeStream, wide, 40 ) == true );
            writeStream.Flush();
        }
        serialize::ReadStream streamA( buffer, 32 );
        uint32_t valueA = 77;
        serialize_check( test_run_serialize_bits_dest( streamA, valueA, 40 ) == false );
        serialize_check( valueA == 77 );
        serialize_check( streamA.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream streamB( buffer, 32 );
        uint32_t valueB = 77;
        serialize_check( test_run_read_bits_dest( streamB, valueB, 40 ) == false );
        serialize_check( valueB == 77 );
        serialize_check( streamB.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    // a raw bit read into a signed destination of the field's width reads the bit pattern: ff ff ff ff in 32 bits is -1
    {
        uint8_t buffer[32 + 8] = { 0 };
        {
            serialize::WriteStream writeStream( buffer, 32 );
            uint64_t wide = 0xFFFFFFFFULL;
            serialize_check( test_run_bits( writeStream, wide, 32 ) == true );
            writeStream.Flush();
        }
        serialize::ReadStream streamA( buffer, 32 );
        int32_t valueA = 77;
        serialize_check( test_run_serialize_bits_dest( streamA, valueA, 32 ) == true );
        serialize_check( valueA == -1 );
        serialize::ReadStream streamB( buffer, 32 );
        int32_t valueB = 77;
        serialize_check( test_run_read_bits_dest( streamB, valueB, 32 ) == true );
        serialize_check( valueB == -1 );
    }
    // the same in 64 bits: 01 00 00 00 00 00 00 80 is INT64_MIN + 1
    {
        uint8_t buffer[32 + 8] = { 0 };
        {
            serialize::WriteStream writeStream( buffer, 32 );
            uint64_t wide = 0x8000000000000001ULL;
            serialize_check( test_run_bits( writeStream, wide, 64 ) == true );
            writeStream.Flush();
        }
        serialize::ReadStream streamA( buffer, 32 );
        int64_t valueA = 77;
        serialize_check( test_run_serialize_bits_dest( streamA, valueA, 64 ) == true );
        serialize_check( valueA == INT64_MIN + 1 );
        serialize::ReadStream streamB( buffer, 32 );
        int64_t valueB = 77;
        serialize_check( test_run_read_bits_dest( streamB, valueB, 64 ) == true );
        serialize_check( valueB == INT64_MIN + 1 );
    }
    // and in 8 bits into plain char, whichever signedness char has: c8 reads as the byte c8
    {
        uint8_t buffer[32 + 8] = { 0xC8 };
        serialize::ReadStream streamA( buffer, 32 );
        char valueA = 'x';
        serialize_check( test_run_serialize_bits_dest( streamA, valueA, 8 ) == true );
        serialize_check( uint8_t( valueA ) == 0xC8 );
        serialize::ReadStream streamB( buffer, 32 );
        char valueB = 'x';
        serialize_check( test_run_read_bits_dest( streamB, valueB, 8 ) == true );
        serialize_check( uint8_t( valueB ) == 0xC8 );
    }
    // a raw bit field wider than a signed destination: ffc8 in 16 bits is the low 16 bits of -56, so it reads into a signed char as -56
    {
        uint8_t buffer[32 + 8] = { 0xC8, 0xFF };
        serialize::ReadStream streamA( buffer, 32 );
        signed char valueA = 7;
        serialize_check( test_run_serialize_bits_dest( streamA, valueA, 16 ) == true );
        serialize_check( valueA == -56 );
        serialize::ReadStream streamB( buffer, 32 );
        signed char valueB = 7;
        serialize_check( test_run_read_bits_dest( streamB, valueB, 16 ) == true );
        serialize_check( valueB == -56 );
    }
    // but 00c8 in 16 bits is 200, which no signed char holds, so it is refused
    {
        uint8_t buffer[32 + 8] = { 0xC8 };
        serialize::ReadStream streamA( buffer, 32 );
        signed char valueA = 7;
        serialize_check( test_run_serialize_bits_dest( streamA, valueA, 16 ) == false );
        serialize_check( valueA == 7 );
        serialize_check( streamA.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        serialize::ReadStream streamB( buffer, 32 );
        signed char valueB = 7;
        serialize_check( test_run_read_bits_dest( streamB, valueB, 16 ) == false );
        serialize_check( valueB == 7 );
        serialize_check( streamB.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    // a ranged read keeps the sign: -1 over [-5,5] does not fit an unsigned destination of the same width
    {
        uint8_t buffer[32 + 8] = { 0 };
        {
            serialize::WriteStream writeStream( buffer, 32 );
            int32_t wide = -1;
            writeStream.SerializeInteger( wide, -5, 5 );
            writeStream.Flush();
        }
        serialize::ReadStream streamA( buffer, 32 );
        uint32_t valueA = 77;
        serialize_check( test_run_serialize_int_signed_dest( streamA, valueA ) == false );
        serialize_check( valueA == 77 );
        serialize_check( streamA.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
}

inline void test_read_stream_initialize_padded()
{
    uint8_t written[64];
    serialize::WriteStream writeStream( written, 64 );
    // 8 + bits_required(0,10) is 12 bits, 2 bytes — not a multiple of 8, so the
    // final window reaches past the data and the slack is load-bearing.
    uint32_t marker = 0xAF;
    writeStream.SerializeBits( marker, 8 );
    writeStream.SerializeInteger( 7, 0, 10 );
    writeStream.Flush();
    const int64_t bytes = writeStream.GetBytesProcessed();
    serialize_check( bytes > 0 );
    serialize_check( ( bytes % 8 ) != 0 );

    uint8_t * tight = (uint8_t *) malloc( (size_t) bytes );
    serialize_check( tight != NULL );
    memcpy( tight, written, (size_t) bytes );

    uint8_t dest[64 + 8];
    memset( dest, 0xFF, sizeof( dest ) );
    serialize::ReadStream readStream;
    serialize_check( readStream.InitializePadded( dest, (int64_t) sizeof( dest ), tight, bytes ) == true );
    serialize_check( memcmp( dest, tight, (size_t) bytes ) == 0 );
    for ( int i = 0; i < 8; i++ )
        serialize_check( dest[bytes + i] == 0 );
    uint32_t got = 0;
    int value = 0;
    serialize_check( readStream.SerializeBits( got, 8 ) == true );
    serialize_check( got == 0xAF );
    serialize_check( readStream.SerializeInteger( value, 0, 10 ) == true );
    serialize_check( value == 7 );

    {
        serialize::ReadStream empty;
        memset( dest, 0xFF, sizeof( dest ) );
        serialize_check( empty.InitializePadded( dest, (int64_t) sizeof( dest ), tight, 0 ) == true );
        for ( int i = 0; i < 8; i++ )
            serialize_check( dest[i] == 0 );
        uint32_t bit = 0;
        serialize_check( empty.SerializeBits( bit, 1 ) == false );
    }
    free( tight );

    // a dest that cannot hold payload+8 is refused in every build as value_out_of_range, with no
    // assertion: a reader never traps (IMPLEMENTING.md U7, U16), so this runs in debug too
    {
        serialize::ReadStream tooSmall;
        uint8_t tiny[16];
        memset( tiny, 0xFF, sizeof( tiny ) );
        serialize_check( tooSmall.InitializePadded( tiny, (int64_t) sizeof( tiny ), written, (int64_t) sizeof( tiny ) ) == false );
        serialize_check( tooSmall.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
        for ( int i = 0; i < (int) sizeof( tiny ); i++ )
            serialize_check( tiny[i] == 0xFF );
        uint32_t after = 0xFFFFFFFF;
        serialize_check( tooSmall.SerializeBits( after, 8 ) == false );
        serialize_check( after == 0xFFFFFFFF );
    }
    {
        serialize::ReadStream shortByOne;
        uint8_t undersized[16];
        memset( undersized, 0xFF, sizeof( undersized ) );
        serialize_check( shortByOne.InitializePadded( undersized, (int64_t) sizeof( undersized ), written, (int64_t) sizeof( undersized ) - 7 ) == false );
        serialize_check( undersized[0] == 0xFF );
    }
    {
        serialize::ReadStream exactSlack;
        uint8_t undersized[16];
        memset( undersized, 0xFF, sizeof( undersized ) );
        serialize_check( exactSlack.InitializePadded( undersized, (int64_t) sizeof( undersized ), written, (int64_t) sizeof( undersized ) - 8 ) == true );
        serialize_check( memcmp( undersized, written, sizeof( undersized ) - 8 ) == 0 );
        for ( int i = 0; i < 8; i++ )
            serialize_check( undersized[sizeof( undersized ) - 8 + (size_t) i] == 0 );
    }
}

inline void test_read_stream_bits_remaining()
{
    const int BufferSize = 64;
    uint8_t buffer[BufferSize + 8];
    memset( buffer, 0, sizeof( buffer ) );

    serialize::WriteStream writeStream( buffer, BufferSize );
    uint32_t a = 5;
    uint32_t b = 0xABCD;
    writeStream.SerializeBits( a, 3 );
    writeStream.SerializeBits( b, 16 );
    writeStream.Flush();
    const int64_t bytesWritten = writeStream.GetBytesProcessed();
    serialize_check( bytesWritten == 3 );                              // 19 bits round up to 3 bytes

    // the stream answers exactly what its reader knows, before, during and after a run of reads
    {
        serialize::ReadStream readStream( buffer, bytesWritten );
        serialize_check( readStream.GetBitsRemaining() == bytesWritten * 8 );
        serialize_check( readStream.GetBitsRemaining() + readStream.GetBitsProcessed() == bytesWritten * 8 );

        uint32_t a_in = 0;
        serialize_check( readStream.SerializeBits( a_in, 3 ) == true );
        serialize_check( a_in == 5 );
        serialize_check( readStream.GetBitsRemaining() == bytesWritten * 8 - 3 );

        uint32_t b_in = 0;
        serialize_check( readStream.SerializeBits( b_in, 16 ) == true );
        serialize_check( b_in == 0xABCD );
        serialize_check( readStream.GetBitsRemaining() == bytesWritten * 8 - 19 );
        serialize_check( readStream.GetBitsRemaining() + readStream.GetBitsProcessed() == bytesWritten * 8 );

        // the single fixed size guard: 5 bits fit, 6 do not
        serialize_check( readStream.GetBitsRemaining() >= 5 );
        serialize_check( !( readStream.GetBitsRemaining() >= 6 ) );

        serialize_check( readStream.SerializeEnd() == true );
        serialize_check( readStream.GetBitsRemaining() == 0 );
    }

    // an empty stream has nothing left to read
    {
        serialize::ReadStream readStream( buffer, 0 );
        serialize_check( readStream.GetBitsRemaining() == 0 );
    }

    // a failed stream answers negative, so the guard refuses it for every bit count, zero included
    {
        serialize::ReadStream readStream( buffer, bytesWritten );
        uint32_t value = 0;
        serialize_check( readStream.SerializeBits( value, 32 ) == false );   // 32 bits past a 24 bit stream
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_PAST_END );
        serialize_check( readStream.GetBitsRemaining() < 0 );
        serialize_check( !( readStream.GetBitsRemaining() >= 0 ) );

        // re-initialization clears it
        readStream.Initialize( buffer, bytesWritten );
        serialize_check( readStream.GetBitsRemaining() == bytesWritten * 8 );
    }
}

#if !SERIALIZE_NO_FLOAT
inline void test_compressed_float_validation()
{
    // a malicious packet can encode integer values above maxIntegerValue in the bit headroom. reads must reject them.
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        uint32_t out_of_range = 1023;                       // maxIntegerValue is 1000 for [0,10] at res 0.01 -> 10 bits
        writeStream.SerializeBits( out_of_range, 10 );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        float value = 0.0f;
        serialize_check( serialize::serialize_compressed_float_internal( readStream, value, 0.0f, 10.0f, 0.01f ) == false );
    }

    // huge delta / res ratios must not overflow the uint32 quantization range (undefined behavior)
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        float written = 5000000000.0f;
        serialize_check( serialize::serialize_compressed_float_internal( writeStream, written, 0.0f, 10000000000.0f, 1.0f ) == true );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        float value = 0.0f;
        serialize_check( serialize::serialize_compressed_float_internal( readStream, value, 0.0f, 10000000000.0f, 1.0f ) == true );
        serialize_check( fabs( value - written ) <= 4096.0f );
    }

    // writing NaN is non-conforming and asserts in debug (STANDARD.md, adopted 2026-08-15;
    // test_compressed_float_non_finite_asserts proves the assert fires). in release the
    // asserts compile out and the clamp is the backstop: a NaN value must not reach the
    // uint32 cast (clamp comparisons are all false for NaN).
#if defined( NDEBUG )
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        uint32_t nan_bits = 0x7fc00000;                 // quiet NaN bit pattern, built without the NAN macro (finite-math builds reject it)
        float written = 0.0f;
        memcpy( &written, &nan_bits, 4 );
        serialize_check( serialize::serialize_compressed_float_internal( writeStream, written, 0.0f, 10.0f, 0.01f ) == true );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        float value = -1.0f;
        serialize_check( serialize::serialize_compressed_float_internal( readStream, value, 0.0f, 10.0f, 0.01f ) == true );
        serialize_check( value >= 0.0f && value <= 10.0f );      // NaN clamps to the low end of the range
    }
#endif // #if defined( NDEBUG )
}
#endif // !SERIALIZE_NO_FLOAT

#if defined( SERIALIZE_DEBUG ) && ( defined( __unix__ ) || defined( __APPLE__ ) )

#include <unistd.h>         // fork, pipe, read, close, dup2, _exit
#include <sys/wait.h>       // waitpid
#include <signal.h>         // raise, SIGABRT, SIGTERM

// run fn in a forked child with its stderr captured, and report whether it died on SIGABRT
// carrying an assertion message that names expected_condition. That is what a fired debug
// assert looks like from outside (assert calls abort). A child killed by any other signal,
// or one that exits normally, is not an assertion firing.
inline bool serialize_test_assert_fires( void (*fn)(), const char * expected_condition )
{
    fflush( stdout );
    fflush( stderr );
    int pipe_fds[2];
    if ( pipe( pipe_fds ) != 0 )
        return false;
    pid_t pid = fork();
    if ( pid == 0 )
    {
        close( pipe_fds[0] );
        if ( dup2( pipe_fds[1], STDERR_FILENO ) < 0 )
            _exit( 1 );
        close( pipe_fds[1] );
        fn();
        _exit( 0 );                             // the assert did not fire
    }
    close( pipe_fds[1] );
    if ( pid < 0 )
    {
        close( pipe_fds[0] );
        return false;
    }
    char message[1024];
    size_t message_length = 0;
    while ( message_length < sizeof( message ) - 1 )
    {
        const ssize_t count = read( pipe_fds[0], message + message_length, sizeof( message ) - 1 - message_length );
        if ( count <= 0 )
            break;
        message_length += static_cast<size_t>( count );
    }
    close( pipe_fds[0] );
    message[message_length] = '\0';
    int status = 0;
    waitpid( pid, &status, 0 );
    if ( !WIFSIGNALED( status ) || WTERMSIG( status ) != SIGABRT )
        return false;
    return expected_condition == NULL || strstr( message, expected_condition ) != NULL;
}

inline void serialize_test_die_without_assert()
{
    raise( SIGTERM );
}

#if !SERIALIZE_NO_FLOAT
inline void serialize_test_write_non_finite_declaration()
{
    // delta = max - min overflows float32 to +Inf: a non-conforming declaration
    uint8_t buffer[8] = { 0 };
    serialize::WriteStream writeStream( buffer, 8 );
    float value = 0.0f;
    serialize::serialize_compressed_float_internal( writeStream, value, -3e38f, 3e38f, 1.0f );
}

inline void serialize_test_write_non_finite_value()
{
    // a NaN value over a perfectly good declaration: a non-conforming write
    uint8_t buffer[8] = { 0 };
    serialize::WriteStream writeStream( buffer, 8 );
    uint32_t nan_bits = 0x7fc00000;             // quiet NaN bit pattern, built without the NAN macro (finite-math builds reject it)
    float value = 0.0f;
    memcpy( &value, &nan_bits, 4 );
    serialize::serialize_compressed_float_internal( writeStream, value, 0.0f, 10.0f, 0.01f );
}

inline void serialize_test_write_non_finite_value_precomputed()
{
    // the same non-conforming NaN write, through the precomputed entry point directly
    uint8_t buffer[8] = { 0 };
    serialize::WriteStream writeStream( buffer, 8 );
    uint32_t nan_bits = 0x7fc00000;             // quiet NaN bit pattern, built without the NAN macro (finite-math builds reject it)
    float value = 0.0f;
    memcpy( &value, &nan_bits, 4 );
    serialize::serialize_compressed_float_precomputed_internal( writeStream, value, 1000, 10, 10.0f, 0.0f );
}

inline void serialize_test_precomputed_inconsistent_bits()
{
    // a wire width that disagrees with the step count is a caller bug: the field would not
    // occupy the width every other conforming implementation of the declaration expects
    uint8_t buffer[8] = { 0 };
    serialize::WriteStream writeStream( buffer, 8 );
    float value = 5.0f;
    serialize::serialize_compressed_float_precomputed_internal( writeStream, value, 1000, 11, 10.0f, 0.0f );
}
#endif // !SERIALIZE_NO_FLOAT

#endif // #if defined( SERIALIZE_DEBUG ) && ( defined( __unix__ ) || defined( __APPLE__ ) )

#if !SERIALIZE_NO_FLOAT
inline void test_compressed_float_non_finite_asserts()
{
    // STANDARD.md, compressed_float (adopted 2026-08-15): a declaration whose delta or
    // values is not finite in float32 is non-conforming, and writing a non-finite value is
    // non-conforming -- conforming writers assert in debug builds. prove each assert fires,
    // in a forked child so the abort is observed rather than suffered.
#if defined( SERIALIZE_DEBUG ) && ( defined( __unix__ ) || defined( __APPLE__ ) )
    serialize_check( serialize_test_assert_fires( serialize_test_write_non_finite_declaration, "float_is_finite( delta )" ) == true );
    serialize_check( serialize_test_assert_fires( serialize_test_write_non_finite_value, "float_is_finite( value )" ) == true );
#else
    // silently skipped: needs an assert-enabled build and fork. An expected
    // skip is not information — the suite prints test names and failures only.
#endif // #if defined( SERIALIZE_DEBUG ) && ( defined( __unix__ ) || defined( __APPLE__ ) )
}
#endif // !SERIALIZE_NO_FLOAT

inline void test_assert_death_is_recognized()
{
    // a child that dies on a signal other than an assertion must not be counted as one
#if defined( SERIALIZE_DEBUG ) && ( defined( __unix__ ) || defined( __APPLE__ ) )
    serialize_check( serialize_test_assert_fires( serialize_test_die_without_assert, NULL ) == false );
#if !SERIALIZE_NO_FLOAT
    serialize_check( serialize_test_assert_fires( serialize_test_write_non_finite_value, "float_is_finite( value )" ) == true );
#endif // !SERIALIZE_NO_FLOAT
#else
    // silently skipped: needs an assert-enabled build and fork.
#endif // #if defined( SERIALIZE_DEBUG ) && ( defined( __unix__ ) || defined( __APPLE__ ) )
}

#if !SERIALIZE_NO_FLOAT
inline void test_compressed_float_precomputed_asserts()
{
    // the precomputed entry point carries the same write-side contract as
    // serialize_compressed_float (a non-finite value asserts, STANDARD.md) plus its own:
    // constants that are not what serialize_compressed_float_params derives are a caller
    // bug. prove each assert fires, in a forked child so the abort is observed rather
    // than suffered.
#if defined( SERIALIZE_DEBUG ) && ( defined( __unix__ ) || defined( __APPLE__ ) )
    serialize_check( serialize_test_assert_fires( serialize_test_write_non_finite_value_precomputed, "float_is_finite( value )" ) == true );
    serialize_check( serialize_test_assert_fires( serialize_test_precomputed_inconsistent_bits, "bits == bits_required( 0, max_integer_value )" ) == true );
#else
    // silently skipped: needs an assert-enabled build and fork. An expected
    // skip is not information — the suite prints test names and failures only.
#endif // #if defined( SERIALIZE_DEBUG ) && ( defined( __unix__ ) || defined( __APPLE__ ) )
}

inline void test_compressed_float_precomputed_validation()
{
    // the constants serialize_compressed_float derives on every call, derived once instead:
    // the precomputed read path must refuse the same smuggled integers and accept the same
    // conforming ones as the derive-per-call path.
    uint32_t max_integer_value = 0;
    int bits = 0;
    float delta = 0.0f;
    serialize::serialize_compressed_float_params( 0.0f, 10.0f, 0.01f, max_integer_value, bits, delta );
    serialize_check( max_integer_value == 1000 );
    serialize_check( bits == 10 );
    serialize_check( delta == 10.0f );

    // a malicious packet can encode integer values above max_integer_value in the bit headroom. reads must reject them.
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        uint32_t out_of_range = 1023;                       // max_integer_value is 1000 for [0,10] at res 0.01 -> 10 bits
        writeStream.SerializeBits( out_of_range, 10 );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        float value = 0.0f;
        serialize_check( serialize::serialize_compressed_float_precomputed_internal( readStream, value, max_integer_value, bits, delta, 0.0f ) == false );
    }

    // the highest conforming integer still decodes
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        uint32_t top_of_range = 1000;
        writeStream.SerializeBits( top_of_range, 10 );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 8 );
        float value = 0.0f;
        serialize_check( serialize::serialize_compressed_float_precomputed_internal( readStream, value, max_integer_value, bits, delta, 0.0f ) == true );
        serialize_check( value == 10.0f );                  // 1000 / 1000 * 10 + 0: exact at the top of the range
    }
}
#endif // !SERIALIZE_NO_FLOAT

// Fixed point test helpers. Every configuration in the matrix runs the same case list, and every
// round trip also runs the measure stream and requires exact agreement with the write stream:
// fixed point serialization involves no alignment, so measure is exact, not just conservative.

template <int IntegerBits, int FractionalBits, int64_t MinUnits, int64_t MaxUnits, typename Storage>
inline void check_fixed_round_trip( Storage raw_value )
{
    uint8_t buffer[32 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

    serialize::WriteStream writeStream( buffer, 32 );
    Storage written = raw_value;
    serialize_check( ( serialize::serialize_fixed_internal<IntegerBits, FractionalBits, MinUnits, MaxUnits>( writeStream, written ) ) == true );
    writeStream.Flush();

    serialize::MeasureStream measureStream;
    Storage measured = raw_value;
    serialize_check( ( serialize::serialize_fixed_internal<IntegerBits, FractionalBits, MinUnits, MaxUnits>( measureStream, measured ) ) == true );
    serialize_check( measureStream.GetBitsProcessed() == writeStream.GetBitsProcessed() );

    serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
    Storage read_back = 0;
    serialize_check( ( serialize::serialize_fixed_internal<IntegerBits, FractionalBits, MinUnits, MaxUnits>( readStream, read_back ) ) == true );
    serialize_check( read_back == raw_value );
}

template <int IntegerBits, int FractionalBits, int64_t MinUnits, int64_t MaxUnits, typename Storage>
inline void check_fixed_cases( Storage one_unit )
{
    // the multiplications keep the Storage typed operand on the left, so the emulated 128 bit
    // types (member operators only) work as Storage here too
    const Storage raw_min = Storage( one_unit * Storage( MinUnits ) );
    const Storage raw_max = Storage( one_unit * Storage( MaxUnits ) );

    // exact raw bounds, and one raw step inside each
    check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( raw_min );
    check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( raw_max );
    check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( Storage( raw_min + 1 ) );
    check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( Storage( raw_max - 1 ) );

    // whole unit values one unit inside each bound
    check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( Storage( one_unit * Storage( MinUnits + 1 ) ) );
    check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( Storage( one_unit * Storage( MaxUnits - 1 ) ) );

    // a value with every fraction bit set
    check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( Storage( raw_min + one_unit - 1 ) );

    // the middle of the range, computed without overflowing the storage type
    check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( Storage( raw_min / 2 + raw_max / 2 ) );

    // zero, one and minus one whole units, where the bounds allow them
    if ( MinUnits <= 0 && MaxUnits >= 0 )
    {
        check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( Storage( 0 ) );
    }
    if ( MinUnits <= 1 && MaxUnits >= 1 )
    {
        check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( one_unit );
    }
    if ( MinUnits <= -1 && MaxUnits >= -1 )
    {
        check_fixed_round_trip<IntegerBits, FractionalBits, MinUnits, MaxUnits>( Storage( Storage( 0 ) - one_unit ) );
    }
}

template <int IntegerBits, int FractionalBits, int64_t MinUnits, int64_t MaxUnits, typename Storage>
inline void check_fixed_rejects_out_of_range( Storage )
{
    // recompute the wire parameters independently of the codec, then hand build a stream encoding
    // an offset of exactly raw_range + 1: one raw step past raw_max, smuggled into the bit headroom
    const uint64_t raw_range = ( uint64_t( MaxUnits ) << FractionalBits ) - ( uint64_t( MinUnits ) << FractionalBits );
    const int bits = serialize::bits_required64( 0, raw_range );

    const uint64_t max_encodable = ( bits < 64 ) ? ( ( uint64_t(1) << bits ) - 1 ) : 0xFFFFFFFFFFFFFFFFULL;
    if ( raw_range == max_encodable )
    {
        return;                             // no headroom: every encoding decodes in range for this configuration
    }

    const uint64_t smuggled = raw_range + 1;

    uint8_t buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

    serialize::WriteStream writeStream( buffer, 16 );
    if ( bits <= 32 )
    {
        writeStream.SerializeBits( uint32_t( smuggled ), bits );
    }
    else
    {
        writeStream.SerializeBits( uint32_t( smuggled & 0xFFFFFFFF ), 32 );
        writeStream.SerializeBits( uint32_t( smuggled >> 32 ), bits - 32 );
    }
    writeStream.Flush();

    serialize::ReadStream readStream( buffer, 16 );
    Storage value = 0;
    serialize_check( ( serialize::serialize_fixed_internal<IntegerBits, FractionalBits, MinUnits, MaxUnits>( readStream, value ) ) == false );
}

inline void test_serialize_fixed()
{
    // the storage x Q format matrix. every configuration runs the full case list in check_fixed_cases:
    // exact raw bounds, one raw step inside each, whole unit values inside each bound, all fraction
    // bits set, the middle of the range, and zero / +1.0 / -1.0 units where the bounds allow them.

    // int16_t
    check_fixed_cases<8, 8, -100, +100>( int16_t( 256 ) );
    check_fixed_cases<12, 4, -2000, +2000>( int16_t( 16 ) );

    // int32_t
    check_fixed_cases<16, 16, -30000, +30000>( int32_t( 65536 ) );
    check_fixed_cases<24, 8, -8000000, +8000000>( int32_t( 256 ) );
    check_fixed_cases<32, 0, -100000, +100000>( int32_t( 1 ) );                                 // pure integer Q: fraction_bits == 0 is legal

    // int64_t
    check_fixed_cases<48, 16, -100000000000LL, +100000000000LL>( int64_t( 65536 ) );
    check_fixed_cases<32, 32, -1000000, +1000000>( int64_t( 1 ) << 32 );
    check_fixed_cases<64, 0, -5000000000LL, +5000000000LL>( int64_t( 1 ) );                     // pure integer Q at full width

    // unsigned storage
    check_fixed_cases<16, 0, 0, 60000>( uint16_t( 1 ) );
    check_fixed_cases<16, 16, 0, 60000>( uint32_t( 65536 ) );
    check_fixed_cases<48, 16, 0, 1000000000>( uint64_t( 65536 ) );

    // single unit range: the whole wire is the fractional part
    check_fixed_cases<16, 16, 0, 1>( int32_t( 65536 ) );

    // asymmetric bounds
    check_fixed_cases<48, 16, -3, +100000>( int64_t( 65536 ) );

    // the wire cost is a compile time constant of the call site. pin a few
    {
        uint8_t buffer[16];
        serialize::WriteStream stream( buffer, 16 );
        int64_t value = int64_t( 12345 ) * 65536 + 32768;                                       // 12345.5 in Q48.16
        serialize_check( ( serialize::serialize_fixed_internal<48, 16, -100000, +100000>( stream, value ) ) == true );
        serialize_check( stream.GetBitsProcessed() == 34 );         // 200000 << 16 raw values needs 34 bits
    }
    {
        uint8_t buffer[8];
        serialize::WriteStream stream( buffer, 8 );
        int32_t value = 65536 / 2;                                                              // 0.5 in Q16.16
        serialize_check( ( serialize::serialize_fixed_internal<16, 16, 0, 1>( stream, value ) ) == true );
        serialize_check( stream.GetBitsProcessed() == 17 );         // 1 << 16 raw values needs 17 bits
    }
    {
        uint8_t buffer[8];
        serialize::WriteStream stream( buffer, 8 );
        int16_t value = -832;                                                                   // -3.25 in Q8.8
        serialize_check( ( serialize::serialize_fixed_internal<8, 8, -100, +100>( stream, value ) ) == true );
        serialize_check( stream.GetBitsProcessed() == 16 );         // 200 << 8 raw values needs 16 bits
    }

    // compile time refusals. each of the following fails with a serialize_static_assert, which is the point.
    // kept as comments because a compile failure can't run inside the suite: uncomment one to verify.
    //
    //     int32_t value = 0;
    //     serialize::serialize_fixed_internal<16, 8, 0, 100>( stream, value );                 // 16 + 8 != 32: the Q format doesn't fill the storage type
    //     serialize::serialize_fixed_internal<16, 16, -40000, +40000>( stream, value );        // bounds exceed the Q16.16 whole unit capacity [-32768,32767]
    //     serialize::serialize_fixed_internal<16, 16, 200, 100>( stream, value );              // min must not exceed max (min == max is LEGAL: zero bits, see test_serialize_fixed_degenerate)
    //     float not_an_integer = 0.0f;
    //     serialize::serialize_fixed_internal<16, 16, 0, 100>( stream, not_an_integer );       // storage must be an integer type
    //     int runtime_bound = 100;
    //     serialize_fixed( stream, value, 16, 16, 0, runtime_bound );                          // bounds must be compile time constants
}

inline void test_serialize_fixed_validation()
{
    // a malicious packet can smuggle a raw value past raw_max into the bit headroom of the offset
    // encoding. reads must reject one raw step past the top of the range, on every configuration
    // in the matrix that has headroom.
    check_fixed_rejects_out_of_range<8, 8, -100, +100>( int16_t( 0 ) );
    check_fixed_rejects_out_of_range<12, 4, -2000, +2000>( int16_t( 0 ) );
    check_fixed_rejects_out_of_range<16, 16, -30000, +30000>( int32_t( 0 ) );
    check_fixed_rejects_out_of_range<24, 8, -8000000, +8000000>( int32_t( 0 ) );
    check_fixed_rejects_out_of_range<32, 0, -100000, +100000>( int32_t( 0 ) );
    check_fixed_rejects_out_of_range<48, 16, -100000000000LL, +100000000000LL>( int64_t( 0 ) );
    check_fixed_rejects_out_of_range<32, 32, -1000000, +1000000>( int64_t( 0 ) );
    check_fixed_rejects_out_of_range<64, 0, -5000000000LL, +5000000000LL>( int64_t( 0 ) );
    check_fixed_rejects_out_of_range<16, 0, 0, 60000>( uint16_t( 0 ) );
    check_fixed_rejects_out_of_range<16, 16, 0, 60000>( uint32_t( 0 ) );
    check_fixed_rejects_out_of_range<48, 16, 0, 1000000000>( uint64_t( 0 ) );
    check_fixed_rejects_out_of_range<16, 16, 0, 1>( int32_t( 0 ) );
    check_fixed_rejects_out_of_range<48, 16, -3, +100000>( int64_t( 0 ) );

    // reads past the end of the buffer must fail cleanly
    {
        uint8_t buffer[4 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::ReadStream readStream( buffer, 2 );
        int64_t value = 0;
        serialize_check( ( serialize::serialize_fixed_internal<48, 16, -100000000000LL, +100000000000LL>( readStream, value ) ) == false );
    }
}

inline void test_serialize_fixed_matches_int64()
{
    // fraction_bits == 0 is pure integer Q, and for storage of 64 bits or fewer the fixed point
    // wire format is byte identical to serialize_int64 of the raw value over the raw bounds.
    // sweep values and require identical bytes and identical bit counts: this equivalence binds
    // the new path to the proven one.

    const int64_t values[] = { -5000000000LL, -4999999999LL, -1, 0, +1, 12345678, 4999999999LL, 5000000000LL };

    for ( int i = 0; i < (int) ( sizeof( values ) / sizeof( values[0] ) ); i++ )
    {
        // > 32 bit range: the two group path
        uint8_t fixed_buffer[16] = { 0 };
        serialize::WriteStream fixedStream( fixed_buffer, 16 );
        int64_t fixed_value = values[i];
        serialize_check( ( serialize::serialize_fixed_internal<64, 0, -5000000000LL, +5000000000LL>( fixedStream, fixed_value ) ) == true );
        fixedStream.Flush();

        uint8_t int64_buffer[16] = { 0 };
        serialize::WriteStream int64Stream( int64_buffer, 16 );
        serialize_check( int64Stream.SerializeInteger64( values[i], -5000000000LL, +5000000000LL ) == true );
        int64Stream.Flush();

        serialize_check( fixedStream.GetBitsProcessed() == int64Stream.GetBitsProcessed() );
        serialize_check( memcmp( fixed_buffer, int64_buffer, sizeof( fixed_buffer ) ) == 0 );
    }

    // <= 32 bit range: the single group path, on 32 bit storage
    const int32_t narrow_values[] = { -100000, -99999, -1, 0, +1, 54321, 99999, 100000 };

    for ( int i = 0; i < (int) ( sizeof( narrow_values ) / sizeof( narrow_values[0] ) ); i++ )
    {
        uint8_t fixed_buffer[16] = { 0 };
        serialize::WriteStream fixedStream( fixed_buffer, 16 );
        int32_t fixed_value = narrow_values[i];
        serialize_check( ( serialize::serialize_fixed_internal<32, 0, -100000, +100000>( fixedStream, fixed_value ) ) == true );
        fixedStream.Flush();

        uint8_t int64_buffer[16] = { 0 };
        serialize::WriteStream int64Stream( int64_buffer, 16 );
        serialize_check( int64Stream.SerializeInteger64( narrow_values[i], -100000, +100000 ) == true );
        int64Stream.Flush();

        serialize_check( fixedStream.GetBitsProcessed() == int64Stream.GetBitsProcessed() );
        serialize_check( memcmp( fixed_buffer, int64_buffer, sizeof( fixed_buffer ) ) == 0 );
    }

    // the equivalence is not limited to fraction_bits == 0: for any Q format the wire is
    // serialize_int64 of the raw value over the raw bounds. fixed point adds no wire structure,
    // only the compile time scaling convention.
    const int32_t q16_16_raw_values[] = { -30000 * 65536, -( 3 * 65536 + 16384 ), 0, 65536 / 2, 12345 * 65536 + 1, 30000 * 65536 };

    for ( int i = 0; i < (int) ( sizeof( q16_16_raw_values ) / sizeof( q16_16_raw_values[0] ) ); i++ )
    {
        uint8_t fixed_buffer[16] = { 0 };
        serialize::WriteStream fixedStream( fixed_buffer, 16 );
        int32_t fixed_value = q16_16_raw_values[i];
        serialize_check( ( serialize::serialize_fixed_internal<16, 16, -30000, +30000>( fixedStream, fixed_value ) ) == true );
        fixedStream.Flush();

        uint8_t int64_buffer[16] = { 0 };
        serialize::WriteStream int64Stream( int64_buffer, 16 );
        serialize_check( int64Stream.SerializeInteger64( q16_16_raw_values[i], int64_t( -30000 ) * 65536, int64_t( +30000 ) * 65536 ) == true );
        int64Stream.Flush();

        serialize_check( fixedStream.GetBitsProcessed() == int64Stream.GetBitsProcessed() );
        serialize_check( memcmp( fixed_buffer, int64_buffer, sizeof( fixed_buffer ) ) == 0 );
    }
}

template <int IntegerBits, int FractionalBits, int64_t MinUnits, int64_t MaxUnits, typename Storage>
inline void check_fixed_wide_rejects_out_of_range( Storage )
{
    // recompute the wire parameters independently of the codec, then hand build a stream encoding
    // an offset of exactly raw_range + 1: one raw step past raw_max, smuggled into the bit headroom
    const serialize::uint128_t raw_min = serialize::uint128_t( serialize::int128_t( MinUnits ) ) << FractionalBits;
    const serialize::uint128_t raw_max = serialize::uint128_t( serialize::int128_t( MaxUnits ) ) << FractionalBits;
    const serialize::uint128_t raw_range = raw_max - raw_min;

    int bits = 0;
    for ( serialize::uint128_t x = raw_range; x != 0; x >>= 1 )
    {
        bits++;
    }

    const serialize::uint128_t max_encodable = ( bits < 128 ) ? ( ( serialize::uint128_t( 1 ) << bits ) - 1 ) : ~( serialize::uint128_t( 0 ) );
    if ( raw_range == max_encodable )
    {
        return;                             // no headroom: every encoding decodes in range for this configuration
    }

    serialize::uint128_t smuggled = raw_range + 1;

    uint8_t buffer[24 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

    serialize::WriteStream writeStream( buffer, 24 );
    int bits_left = bits;
    while ( bits_left > 0 )
    {
        const int group_bits = ( bits_left < 32 ) ? bits_left : 32;
        writeStream.SerializeBits( uint32_t( uint64_t( smuggled ) & 0xFFFFFFFF ), group_bits );
        smuggled >>= group_bits;
        bits_left -= group_bits;
    }
    writeStream.Flush();

    serialize::ReadStream readStream( buffer, 24 );
    Storage value = 0;
    serialize_check( ( serialize::serialize_fixed_internal<IntegerBits, FractionalBits, MinUnits, MaxUnits>( readStream, value ) ) == false );
}

inline void test_serialize_fixed_wide()
{
#if defined(__SIZEOF_INT128__)
    // compile time bit counts in the 128 bit domain. the metafunction needs native __int128
    // template parameters, so these checks are the one native only piece of this test
    serialize_check( ( serialize::BitsRequired128<0, 0>::result ) == 0 );
    serialize_check( ( serialize::BitsRequired128<0, 1>::result ) == 1 );
    serialize_check( ( serialize::BitsRequired128<0, ( serialize::uint128_t( 1 ) << 64 )>::result ) == 65 );
    serialize_check( ( serialize::BitsRequired128<0, ~( serialize::uint128_t( 0 ) )>::result ) == 128 );
#endif // #if defined(__SIZEOF_INT128__)

    // the matrix, wide: Q112.16 with a raw range past 64 bits (three groups on the wire), Q112.16
    // with a small range (a single group on wide storage), Q64.64 (the fraction alone spans 64 bits),
    // Q64.64 over the full unit range (128 bits on the wire, four groups), and the unsigned wide case.
    check_fixed_cases<112, 16, -1152921504606846976LL, +1152921504606846976LL>( serialize::int128_t( 65536 ) );     // ±2^60 units: 78 bits on the wire
    check_fixed_cases<112, 16, -2, +2>( serialize::int128_t( 65536 ) );
    check_fixed_cases<64, 64, -1000, +1000>( serialize::int128_t( 1 ) << 64 );
    check_fixed_cases<64, 64, INT64_MIN, INT64_MAX>( serialize::int128_t( 1 ) << 64 );                              // full unit range: 128 bits on the wire
    check_fixed_cases<112, 16, 0, 2305843009213693952LL>( serialize::uint128_t( 65536 ) );                          // 2^61 units, unsigned

    // the 33..64 bit two group band on wide storage: both boundaries exactly, plus the example's
    // own Q112.16 ±1e11 shape (54 bits), which used to live only in example.cpp and not in CI
    check_fixed_cases<112, 16, -32768, +32768>( serialize::int128_t( 65536 ) );                                     // 33 bits: the band's low edge
    check_fixed_cases<112, 16, -100000000000LL, +100000000000LL>( serialize::int128_t( 65536 ) );                   // 54 bits: the example's shape
    check_fixed_cases<112, 16, -140737488355328LL, +140737488355327LL>( serialize::int128_t( 65536 ) );             // 64 bits: the band's high edge

    // the wire cost is a compile time constant of the call site, wide paths included. pin a few
    {
        uint8_t buffer[16];
        serialize::WriteStream stream( buffer, 16 );
        serialize::int128_t value = serialize::int128_t( 12345 ) * 65536;
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, -1152921504606846976LL, +1152921504606846976LL>( stream, value ) ) == true );
        serialize_check( stream.GetBitsProcessed() == 78 );         // 2^61 << 16 raw values needs 78 bits
    }
    {
        uint8_t buffer[24];
        serialize::WriteStream stream( buffer, 24 );
        serialize::int128_t value = 0;
        serialize_check( ( serialize::serialize_fixed_internal<64, 64, INT64_MIN, INT64_MAX>( stream, value ) ) == true );
        serialize_check( stream.GetBitsProcessed() == 128 );        // the full unit range costs the full storage width
    }
    {
        uint8_t buffer[16];
        serialize::WriteStream stream( buffer, 16 );
        serialize::int128_t value = serialize::int128_t( 12345678901LL ) * serialize::int128_t( 65536 );
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, -100000000000LL, +100000000000LL>( stream, value ) ) == true );
        serialize_check( stream.GetBitsProcessed() == 54 );         // the example's shape: 2e11 << 16 raw values needs 54 bits, inside the two group band
    }
    {
        uint8_t buffer[16];
        serialize::WriteStream stream( buffer, 16 );
        serialize::int128_t value = 0;
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, -32768, +32768>( stream, value ) ) == true );
        serialize_check( stream.GetBitsProcessed() == 33 );         // the band's low edge
    }
    {
        uint8_t buffer[16];
        serialize::WriteStream stream( buffer, 16 );
        serialize::int128_t value = 0;
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, -140737488355328LL, +140737488355327LL>( stream, value ) ) == true );
        serialize_check( stream.GetBitsProcessed() == 64 );         // the band's high edge
    }

    // one raw step past raw_max must be rejected on read, through every group structure —
    // the 33..64 bit two group band included
    check_fixed_wide_rejects_out_of_range<112, 16, -1152921504606846976LL, +1152921504606846976LL>( serialize::int128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<112, 16, -2, +2>( serialize::int128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<64, 64, -1000, +1000>( serialize::int128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<112, 16, 0, 2305843009213693952LL>( serialize::uint128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<112, 16, -32768, +32768>( serialize::int128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<112, 16, -100000000000LL, +100000000000LL>( serialize::int128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<112, 16, -140737488355328LL, +140737488355327LL>( serialize::int128_t( 0 ) );

    // reads past the end of the buffer must fail cleanly
    {
        uint8_t buffer[4 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::ReadStream readStream( buffer, 4 );
        serialize::int128_t value = 0;
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, -1152921504606846976LL, +1152921504606846976LL>( readStream, value ) ) == false );
    }
}

inline void test_serialize_fixed_wide_emulated()
{
    // the wide codec is representation generic: the emulated 128 bit pair works as storage, which
    // is what makes wide fixed point available on compilers without native __int128. run the wide
    // case list through the emulated types explicitly, on every platform — where native exists
    // this doubles as proof that both representations drive the same codec.
    check_fixed_cases<112, 16, -1152921504606846976LL, +1152921504606846976LL>( ::serialize_int128_t( 65536 ) );
    check_fixed_cases<112, 16, -2, +2>( ::serialize_int128_t( 65536 ) );
    check_fixed_cases<64, 64, -1000, +1000>( ::serialize_int128_t( 1 ) << 64 );
    check_fixed_cases<64, 64, INT64_MIN, INT64_MAX>( ::serialize_int128_t( 1 ) << 64 );
    check_fixed_cases<112, 16, 0, 2305843009213693952LL>( ::serialize_uint128_t( 65536 ) );

    // the 33..64 bit two group band on emulated wide storage: both boundaries and the example's shape
    check_fixed_cases<112, 16, -32768, +32768>( ::serialize_int128_t( 65536 ) );
    check_fixed_cases<112, 16, -100000000000LL, +100000000000LL>( ::serialize_int128_t( 65536 ) );
    check_fixed_cases<112, 16, -140737488355328LL, +140737488355327LL>( ::serialize_int128_t( 65536 ) );

    // one raw step past raw_max must be rejected through the emulated read path too
    check_fixed_wide_rejects_out_of_range<112, 16, -1152921504606846976LL, +1152921504606846976LL>( ::serialize_int128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<64, 64, -1000, +1000>( ::serialize_int128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<112, 16, 0, 2305843009213693952LL>( ::serialize_uint128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<112, 16, -32768, +32768>( ::serialize_int128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<112, 16, -100000000000LL, +100000000000LL>( ::serialize_int128_t( 0 ) );
    check_fixed_wide_rejects_out_of_range<112, 16, -140737488355328LL, +140737488355327LL>( ::serialize_int128_t( 0 ) );

#if defined(__SIZEOF_INT128__)
    // cross representation wire identity: native and emulated storage must produce byte identical
    // wire through the same configuration, and each must read the other's bytes back exactly
    {
        const int64_t raw = -( int64_t( 54321 ) * 65536 + 12345 );

        uint8_t native_buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data
        serialize::WriteStream nativeStream( native_buffer, 16 );
        serialize::int128_t native_value = raw;
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, -1152921504606846976LL, +1152921504606846976LL>( nativeStream, native_value ) ) == true );
        nativeStream.Flush();

        uint8_t emulated_buffer[16 + 8] = { 0 };
        serialize::WriteStream emulatedStream( emulated_buffer, 16 );
        ::serialize_int128_t emulated_value( raw );
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, -1152921504606846976LL, +1152921504606846976LL>( emulatedStream, emulated_value ) ) == true );
        emulatedStream.Flush();

        serialize_check( nativeStream.GetBitsProcessed() == emulatedStream.GetBitsProcessed() );
        serialize_check( memcmp( native_buffer, emulated_buffer, 16 ) == 0 );

        // read the native bytes back through emulated storage
        serialize::ReadStream readStream( native_buffer, nativeStream.GetBytesProcessed() );
        ::serialize_int128_t read_back( 0 );
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, -1152921504606846976LL, +1152921504606846976LL>( readStream, read_back ) ) == true );
        serialize_check( read_back == ::serialize_int128_t( raw ) );
    }
#endif // #if defined(__SIZEOF_INT128__)
}

inline void test_serialize_fixed_degenerate()
{
    // STANDARD.md: a degenerate range where min == max is LEGAL and costs ZERO
    // BITS on every storage width -- nothing is written, and the reader
    // recovers the value from the range alone: the raw value min << fraction_bits.
    //
    // The wide path is why this test exists (serialize#54): ports computed the
    // wide bit count as bits_required( min, max ) + fraction_bits, which
    // degenerates to fraction_bits ZEROS when min == max while their narrow
    // paths wrote nothing -- the same library disagreeing with itself across
    // the 64/128 storage boundary. This library refused to compile the case
    // outright (static assert min < max), stricter than the format. Both
    // paths must write zero bits, and this test pins each of them.

    // narrow storage: Q16.16
    {
        uint8_t buffer[16] = { 0 };

        serialize::WriteStream writeStream( buffer, 16 );
        int32_t degenerate = 5 * 65536;                              // 5.0 in Q16.16: the raw value IS min << 16
        int32_t after = 3;
        serialize_check( ( serialize::serialize_fixed_internal<16, 16, 5, 5>( writeStream, degenerate ) ) == true );
        serialize_check( writeStream.GetBitsProcessed() == 0 );      // nothing written
        serialize_check( writeStream.SerializeInteger( after, 0, 7 ) );
        serialize_check( writeStream.GetBitsProcessed() == 3 );      // the NEXT field starts at bit 0
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        int32_t read_degenerate = 0;
        int32_t read_after = 0;
        serialize_check( ( serialize::serialize_fixed_internal<16, 16, 5, 5>( readStream, read_degenerate ) ) == true );
        serialize_check( read_degenerate == 5 * 65536 );             // recovered from the range
        serialize_check( readStream.GetBitsProcessed() == 0 );
        serialize_check( readStream.SerializeInteger( read_after, 0, 7 ) );
        serialize_check( read_after == 3 );

        serialize::MeasureStream measureStream;
        int32_t measured = 5 * 65536;
        serialize_check( ( serialize::serialize_fixed_internal<16, 16, 5, 5>( measureStream, measured ) ) == true );
        serialize_check( measureStream.GetBitsProcessed() == 0 );
    }

    // narrow storage, negative degenerate bound: Q48.16 at -7.0 -- the raw min
    // is negative, and the reader must still recover it exactly
    {
        uint8_t buffer[16] = { 0 };

        serialize::WriteStream writeStream( buffer, 16 );
        int64_t degenerate = int64_t( -7 ) * 65536;
        int32_t after = 3;
        serialize_check( ( serialize::serialize_fixed_internal<48, 16, -7, -7>( writeStream, degenerate ) ) == true );
        serialize_check( writeStream.GetBitsProcessed() == 0 );
        serialize_check( writeStream.SerializeInteger( after, 0, 7 ) );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        int64_t read_degenerate = 0;
        int32_t read_after = 0;
        serialize_check( ( serialize::serialize_fixed_internal<48, 16, -7, -7>( readStream, read_degenerate ) ) == true );
        serialize_check( read_degenerate == int64_t( -7 ) * 65536 );
        serialize_check( readStream.SerializeInteger( read_after, 0, 7 ) );
        serialize_check( read_after == 3 );
    }

    // wide storage: Q112.16 -- the path that used to cost fraction_bits zeros
    // in the ports. zero bits here, exactly like the narrow path
    {
        uint8_t buffer[16] = { 0 };

        serialize::WriteStream writeStream( buffer, 16 );
        serialize::int128_t degenerate = serialize::int128_t( 9 * 65536 );  // 9.0 in Q112.16
        int32_t after = 3;
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, 9, 9>( writeStream, degenerate ) ) == true );
        serialize_check( writeStream.GetBitsProcessed() == 0 );      // zero bits, NOT fraction_bits
        serialize_check( writeStream.SerializeInteger( after, 0, 7 ) );
        serialize_check( writeStream.GetBitsProcessed() == 3 );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        serialize::int128_t read_degenerate( 0 );
        int32_t read_after = 0;
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, 9, 9>( readStream, read_degenerate ) ) == true );
        serialize_check( read_degenerate == serialize::int128_t( 9 * 65536 ) );
        serialize_check( readStream.GetBitsProcessed() == 0 );
        serialize_check( readStream.SerializeInteger( read_after, 0, 7 ) );
        serialize_check( read_after == 3 );

        serialize::MeasureStream measureStream;
        serialize::int128_t measured = serialize::int128_t( 9 * 65536 );
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, 9, 9>( measureStream, measured ) ) == true );
        serialize_check( measureStream.GetBitsProcessed() == 0 );
    }

    // wide storage, negative degenerate bound: Q112.16 at -9.0
    {
        uint8_t buffer[16] = { 0 };

        serialize::WriteStream writeStream( buffer, 16 );
        serialize::int128_t degenerate = serialize::int128_t( -9 * 65536 );
        int32_t after = 3;
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, -9, -9>( writeStream, degenerate ) ) == true );
        serialize_check( writeStream.GetBitsProcessed() == 0 );
        serialize_check( writeStream.SerializeInteger( after, 0, 7 ) );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        serialize::int128_t read_degenerate( 0 );
        int32_t read_after = 0;
        serialize_check( ( serialize::serialize_fixed_internal<112, 16, -9, -9>( readStream, read_degenerate ) ) == true );
        serialize_check( read_degenerate == serialize::int128_t( -9 * 65536 ) );
        serialize_check( readStream.SerializeInteger( read_after, 0, 7 ) );
        serialize_check( read_after == 3 );
    }

    // wide storage, emulated representation: Q64.64 over min == max == 0. the
    // old wide formula would have made this 64 bits of zeros -- the fraction
    // alone spans the full 64 bit fractional field. explicitly the emulated
    // pair, so the degenerate path is proven in both representations on every
    // platform
    {
        uint8_t buffer[16] = { 0 };

        serialize::WriteStream writeStream( buffer, 16 );
        ::serialize_int128_t degenerate( 0 );
        int32_t after = 3;
        serialize_check( ( serialize::serialize_fixed_internal<64, 64, 0, 0>( writeStream, degenerate ) ) == true );
        serialize_check( writeStream.GetBitsProcessed() == 0 );      // zero bits, not the 64 bit fractional field
        serialize_check( writeStream.SerializeInteger( after, 0, 7 ) );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
        ::serialize_int128_t read_degenerate( 1 );                   // a wrong value, so recovery is observable
        int32_t read_after = 0;
        serialize_check( ( serialize::serialize_fixed_internal<64, 64, 0, 0>( readStream, read_degenerate ) ) == true );
        serialize_check( read_degenerate == ::serialize_int128_t( 0 ) );
        serialize_check( readStream.SerializeInteger( read_after, 0, 7 ) );
        serialize_check( read_after == 3 );
    }
}

inline void test_serialize_uint128()
{
    // round trips across the value patterns: zero, max, each half alone, alternating bits, distinct halves
    {
        const serialize::uint128_t values[] = {
            0,
            ~( serialize::uint128_t( 0 ) ),
            serialize::uint128_t( 0xFFFFFFFFFFFFFFFFULL ) << 64,                                // high half only
            serialize::uint128_t( 0xFFFFFFFFFFFFFFFFULL ),                                      // low half only
            ( serialize::uint128_t( 0xAAAAAAAAAAAAAAAAULL ) << 64 ) | 0x5555555555555555ULL,    // alternating bits
            ( serialize::uint128_t( 0x0123456789ABCDEFULL ) << 64 ) | 0xFEDCBA9876543210ULL,    // distinct halves
        };

        for ( int i = 0; i < (int) ( sizeof( values ) / sizeof( values[0] ) ); i++ )
        {
            uint8_t buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

            serialize::WriteStream writeStream( buffer, 16 );
            serialize::uint128_t written = values[i];
            serialize_check( serialize::serialize_uint128_internal( writeStream, written ) == true );
            writeStream.Flush();

            serialize::MeasureStream measureStream;
            serialize::uint128_t measured = values[i];
            serialize_check( serialize::serialize_uint128_internal( measureStream, measured ) == true );
            serialize_check( measureStream.GetBitsProcessed() == writeStream.GetBitsProcessed() );
            serialize_check( writeStream.GetBitsProcessed() == 128 );

            serialize::ReadStream readStream( buffer, writeStream.GetBytesProcessed() );
            serialize::uint128_t read_back = 0;
            serialize_check( serialize::serialize_uint128_internal( readStream, read_back ) == true );
            serialize_check( read_back == values[i] );
        }
    }

    // cross form consistency: serialize_uint128 must be byte identical to two serialize_uint64
    // operations on the halves, low half first. this is the portability story: an implementation
    // without a 128 bit type reproduces the wire exactly with two 64 bit operations.
    {
        const uint64_t low_half = 0xFEDCBA9876543210ULL;
        const uint64_t high_half = 0x0123456789ABCDEFULL;

        uint8_t uint128_buffer[16 + 8] = { 0 };
        serialize::WriteStream uint128Stream( uint128_buffer, 16 );
        serialize::uint128_t value = ( serialize::uint128_t( high_half ) << 64 ) | low_half;
        serialize_check( serialize::serialize_uint128_internal( uint128Stream, value ) == true );
        uint128Stream.Flush();

        uint8_t halves_buffer[16 + 8] = { 0 };
        serialize::WriteStream halvesStream( halves_buffer, 16 );
        write_uint64( halvesStream, low_half );
        write_uint64( halvesStream, high_half );
        halvesStream.Flush();

        serialize_check( uint128Stream.GetBitsProcessed() == halvesStream.GetBitsProcessed() );
        serialize_check( memcmp( uint128_buffer, halves_buffer, 16 ) == 0 );
    }

    // golden pin: the wire format for a uint128 is its 16 bytes in little endian order, low half
    // first. pinned forever. additive: the pre-existing golden test below is untouched, and this
    // pin runs on every platform — serialize::uint128_t exists everywhere, so the native and
    // emulated representations must both reproduce exactly these bytes.
    {
        static const uint8_t golden_uint128_bytes[] =
        {
            0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE,
            0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23, 0x01
        };

        const serialize::uint128_t golden_value = ( serialize::uint128_t( 0x0123456789ABCDEFULL ) << 64 ) | 0xFEDCBA9876543210ULL;

        uint8_t buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 16 );
        serialize::uint128_t written = golden_value;
        serialize_check( serialize::serialize_uint128_internal( writeStream, written ) == true );
        writeStream.Flush();
        serialize_check( writeStream.GetBytesProcessed() == 16 );
        serialize_check( memcmp( buffer, golden_uint128_bytes, 16 ) == 0 );

        memcpy( buffer, golden_uint128_bytes, 16 );
        serialize::ReadStream readStream( buffer, 16 );
        serialize::uint128_t read_back = 0;
        serialize_check( serialize::serialize_uint128_internal( readStream, read_back ) == true );
        serialize_check( read_back == golden_value );
    }
}

inline void test_serialize_int128()
{
    typedef serialize::int128_t i128;

    // 1. WIRE IDENTITY WITH serialize_int64 wherever the range fits 64 bits. this is what lets a
    //    schema widen a field without a wire change, so it is pinned by memcmp rather than assumed.
    {
        const int64_t min64 = -5000000000LL;
        const int64_t max64 = +5000000000LL;
        const int64_t values[] = { min64, min64 + 1, -1, 0, +1, 4123456789LL, max64 - 1, max64 };

        for ( int i = 0; i < (int) ( sizeof(values) / sizeof(values[0]) ); i++ )
        {
            uint8_t buffer128[32 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data
            uint8_t buffer64[32 + 8] = { 0 };

            serialize::WriteStream w128( buffer128, 32 );
            serialize_check( w128.SerializeInteger128( i128( values[i] ), i128( min64 ), i128( max64 ) ) == true );
            w128.Flush();

            serialize::WriteStream w64( buffer64, 32 );
            serialize_check( w64.SerializeInteger64( values[i], min64, max64 ) == true );
            w64.Flush();

            serialize_check( w128.GetBitsProcessed() == w64.GetBitsProcessed() );
            serialize_check( w128.GetBytesProcessed() == w64.GetBytesProcessed() );
            serialize_check( memcmp( buffer128, buffer64, (size_t) w64.GetBytesProcessed() ) == 0 );

            serialize::ReadStream readStream( buffer128, 32 );
            i128 read_back = 0;
            serialize_check( readStream.SerializeInteger128( read_back, i128( min64 ), i128( max64 ) ) == true );
            serialize_check( read_back == i128( values[i] ) );
        }
    }

    // 2. the wide bands the 64 bit path cannot express at all: three group and four group ranges,
    //    including the widest possible range, which exercises the fourth group and the unsigned
    //    domain subtraction that a signed one would overflow
    {
        const i128 wide_min = -( i128( 1 ) << 100 );
        const i128 wide_max =  ( i128( 1 ) << 100 );
        const i128 values[] = { wide_min, wide_min + 1, i128( -1 ), i128( 0 ), i128( 1 ), ( i128( 1 ) << 99 ), wide_max - 1, wide_max };

        for ( int i = 0; i < (int) ( sizeof(values) / sizeof(values[0]) ); i++ )
        {
            uint8_t buffer[32 + 8] = { 0 };

            serialize::WriteStream writeStream( buffer, 32 );
            serialize_check( writeStream.SerializeInteger128( values[i], wide_min, wide_max ) == true );
            writeStream.Flush();
            serialize_check( writeStream.GetBitsProcessed() == 102 );        // bits_required128( -2^100, 2^100 ) == 102

            serialize::ReadStream readStream( buffer, 32 );
            i128 read_back = 0;
            serialize_check( readStream.SerializeInteger128( read_back, wide_min, wide_max ) == true );
            serialize_check( read_back == values[i] );
        }
    }

    // 3. the full 128 bit range: every group full, and the range is wider than 2^127
    {
        const i128 full_min = i128( ( serialize::uint128_t( 1 ) << 127 ) );                  // INT128_MIN
        const i128 full_max = i128( ~( serialize::uint128_t( 1 ) << 127 ) );                 // INT128_MAX
        const i128 values[] = { full_min, full_min + 1, i128( -1 ), i128( 0 ), i128( 1 ), full_max - 1, full_max };

        for ( int i = 0; i < (int) ( sizeof(values) / sizeof(values[0]) ); i++ )
        {
            uint8_t buffer[32 + 8] = { 0 };

            serialize::WriteStream writeStream( buffer, 32 );
            serialize_check( writeStream.SerializeInteger128( values[i], full_min, full_max ) == true );
            writeStream.Flush();
            serialize_check( writeStream.GetBitsProcessed() == 128 );

            serialize::ReadStream readStream( buffer, 32 );
            i128 read_back = 0;
            serialize_check( readStream.SerializeInteger128( read_back, full_min, full_max ) == true );
            serialize_check( read_back == values[i] );
        }
    }

    // 4. the measure stream must agree with the write stream exactly, at every group width
    {
        const i128 cases[][3] =
        {
            { i128( 0 ), i128( 0 ), i128( 255 ) },
            { i128( 7 ), i128( -5000000000LL ), i128( +5000000000LL ) },
            { i128( 1 ), -( i128( 1 ) << 100 ), ( i128( 1 ) << 100 ) },
            { i128( 0 ), i128( ( serialize::uint128_t( 1 ) << 127 ) ), i128( ~( serialize::uint128_t( 1 ) << 127 ) ) },
        };

        for ( int i = 0; i < (int) ( sizeof(cases) / sizeof(cases[0]) ); i++ )
        {
            uint8_t buffer[32 + 8] = { 0 };

            serialize::WriteStream writeStream( buffer, 32 );
            serialize_check( writeStream.SerializeInteger128( cases[i][0], cases[i][1], cases[i][2] ) == true );
            writeStream.Flush();

            serialize::MeasureStream measureStream;
            serialize_check( measureStream.SerializeInteger128( cases[i][0], cases[i][1], cases[i][2] ) == true );
            serialize_check( measureStream.GetBitsProcessed() == writeStream.GetBitsProcessed() );
        }
    }

    // 5. a value outside the bounds must be REFUSED on read. the bit count is identical for both
    //    bound pairs here, so the reader consumes the same bits and the range check is what
    //    convicts it — proving the refusal, not just the absence of a crash
    {
        uint8_t buffer[32 + 8] = { 0 };

        serialize::WriteStream writeStream( buffer, 32 );
        serialize_check( writeStream.SerializeInteger128( i128( 255 ), i128( 0 ), i128( 255 ) ) == true );
        writeStream.Flush();

        serialize_check( serialize::bits_required128( serialize::uint128_t( 0 ), serialize::uint128_t( 200 ) ) == 8 );

        serialize::ReadStream readStream( buffer, 32 );
        i128 read_back = 0;
        serialize_check( readStream.SerializeInteger128( read_back, i128( 0 ), i128( 200 ) ) == false );
    }

    // 6. a truncated buffer must be refused rather than read past the end
    {
        uint8_t buffer[32 + 8] = { 0 };

        serialize::ReadStream readStream( buffer, 4 );          // 32 bits available, 128 required
        i128 read_back = 0;
        serialize_check( readStream.SerializeInteger128( read_back, i128( ( serialize::uint128_t( 1 ) << 127 ) ), i128( ~( serialize::uint128_t( 1 ) << 127 ) ) ) == false );
    }

    // 7. THE GOLDEN PIN, and its bytes were derived from STANDARD.md's stated rule in the
    //    conformance checker's language, not read back out of this implementation — so this
    //    memcmp is the document and the code agreeing, rather than the code agreeing with itself.
    //    Bounds of +/- 2^70 need 72 bits, which is the THREE GROUP structure: 32, 32, then 8.
    {
        static const uint8_t golden_int128_bytes[] =
        {
            0x11, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE,
            0x3F, 0x00, 0x00, 0x00
        };

        const i128 golden_min = -( i128( 1 ) << 70 );
        const i128 golden_max =  ( i128( 1 ) << 70 );
        const i128 golden_value = -( i128( 0x0123456789ABCDEFLL ) );

        uint8_t buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 16 );
        serialize_check( writeStream.SerializeInteger128( golden_value, golden_min, golden_max ) == true );
        writeStream.Flush();
        serialize_check( writeStream.GetBitsProcessed() == 72 );
        serialize_check( memcmp( buffer, golden_int128_bytes, sizeof( golden_int128_bytes ) ) == 0 );

        memcpy( buffer, golden_int128_bytes, sizeof( golden_int128_bytes ) );
        serialize::ReadStream readStream( buffer, 16 );
        i128 read_back = 0;
        serialize_check( readStream.SerializeInteger128( read_back, golden_min, golden_max ) == true );
        serialize_check( read_back == golden_value );
    }
}

// builds an emulated 128 bit value from its two lanes. the emulated type is defined on every
// platform when tests are enabled — where native __int128 exists it coexists with it, so the
// tests below run everywhere and the differential test can compare the two representations.

inline ::serialize_uint128_t uint128_emulated( uint64_t hi, uint64_t lo )
{
    ::serialize_uint128_t result( lo );
    result.hi = hi;
    return result;
}

inline void test_uint128_emulation()
{
    // known answer checks for the emulated 128 bit unsigned integer, unguarded so they run on
    // every platform — including the ones with no native __int128, where the emulation is the
    // only implementation and the differential test below cannot run.

    const uint64_t lo = 0xFEDCBA9876543210ULL;
    const uint64_t hi = 0x0123456789ABCDEFULL;

    // construction from uint64_t fills the low lane. explicit conversion truncates back to it
    {
        ::serialize_uint128_t value( lo );
        serialize_check( value.lo == lo && value.hi == 0 );
        serialize_check( uint64_t( value ) == lo );
        serialize_check( uint64_t( uint128_emulated( hi, lo ) ) == lo );
    }

    // construction from every standard integer type mirrors native conversion: signed sources
    // sign extend (negatives wrap modulo 2^128), unsigned sources zero extend. these are the
    // exact cross signed cases that diverged before the per-type constructors existed.
    {
        serialize_check( ::serialize_uint128_t( int64_t( -1 ) ) == uint128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL ) );
        serialize_check( ::serialize_uint128_t( INT64_MIN ) == uint128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0x8000000000000000ULL ) );
        serialize_check( ::serialize_uint128_t( uint64_t( 1 ) << 63 ) == uint128_emulated( 0, 0x8000000000000000ULL ) );
        serialize_check( ::serialize_uint128_t( UINT64_MAX ) == uint128_emulated( 0, 0xFFFFFFFFFFFFFFFFULL ) );
        serialize_check( ::serialize_uint128_t( -5 ) == uint128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFBULL ) );       // int: sign extends
        serialize_check( ::serialize_uint128_t( 3000000000U ) == uint128_emulated( 0, 3000000000ULL ) );                          // unsigned: zero extends
        serialize_check( ::serialize_uint128_t( int64_t( 7 ) ) == uint128_emulated( 0, 7 ) );                                     // non negative signed: zero high lane
    }

    // all six comparisons, driven by the high lane, the low lane, and equality
    {
        const ::serialize_uint128_t a = uint128_emulated( 1, 0 );
        const ::serialize_uint128_t b = uint128_emulated( 0, 0xFFFFFFFFFFFFFFFFULL );
        const ::serialize_uint128_t c = uint128_emulated( 1, 1 );
        serialize_check( a > b );                                       // the high lane dominates
        serialize_check( b < a );
        serialize_check( c > a );                                       // the low lane breaks ties
        serialize_check( a >= b && a <= a && a >= a );
        serialize_check( b <= a && b != a && a == a );
        serialize_check( !( a < b ) && !( a == b ) && !( a != a ) );
    }

    // left shift edges: 0, 1, 63, 64, 65, 127, and out of range counts
    {
        const ::serialize_uint128_t value = uint128_emulated( hi, lo );
        serialize_check( ( value << 0 ) == value );
        serialize_check( ( value << 1 ) == uint128_emulated( ( hi << 1 ) | ( lo >> 63 ), lo << 1 ) );
        serialize_check( ( value << 63 ) == uint128_emulated( ( hi << 63 ) | ( lo >> 1 ), lo << 63 ) );
        serialize_check( ( value << 64 ) == uint128_emulated( lo, 0 ) );                    // the low lane becomes the high lane
        serialize_check( ( value << 65 ) == uint128_emulated( lo << 1, 0 ) );
        serialize_check( ( value << 127 ) == uint128_emulated( lo << 63, 0 ) );
        serialize_check( ( value << 128 ) == ::serialize_uint128_t( 0 ) );                        // >= 128 yields zero, documented
        serialize_check( ( value << 200 ) == ::serialize_uint128_t( 0 ) );
    }

    // right shift edges: the mirror image
    {
        const ::serialize_uint128_t value = uint128_emulated( hi, lo );
        serialize_check( ( value >> 0 ) == value );
        serialize_check( ( value >> 1 ) == uint128_emulated( hi >> 1, ( lo >> 1 ) | ( hi << 63 ) ) );
        serialize_check( ( value >> 63 ) == uint128_emulated( hi >> 63, ( lo >> 63 ) | ( hi << 1 ) ) );
        serialize_check( ( value >> 64 ) == uint128_emulated( 0, hi ) );                    // the high lane becomes the low lane
        serialize_check( ( value >> 65 ) == uint128_emulated( 0, hi >> 1 ) );
        serialize_check( ( value >> 127 ) == uint128_emulated( 0, hi >> 63 ) );
        serialize_check( ( value >> 128 ) == ::serialize_uint128_t( 0 ) );                        // >= 128 yields zero, documented
        serialize_check( ( value >> 200 ) == ::serialize_uint128_t( 0 ) );
    }

    // addition carries out of the low lane, subtraction borrows back into it
    {
        const ::serialize_uint128_t max64( 0xFFFFFFFFFFFFFFFFULL );
        const ::serialize_uint128_t all_ones = uint128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL );
        serialize_check( max64 + ::serialize_uint128_t( 1 ) == uint128_emulated( 1, 0 ) );        // carry
        serialize_check( all_ones + ::serialize_uint128_t( 1 ) == ::serialize_uint128_t( 0 ) );         // wraps modulo 2^128
        serialize_check( ::serialize_uint128_t( 0 ) - ::serialize_uint128_t( 1 ) == all_ones );         // borrow wraps back
        serialize_check( uint128_emulated( 1, 0 ) - ::serialize_uint128_t( 1 ) == max64 );        // borrow out of the high lane

        ::serialize_uint128_t accumulator( 0xFFFFFFFFFFFFFFFFULL );
        accumulator += ::serialize_uint128_t( 1 );
        serialize_check( accumulator == uint128_emulated( 1, 0 ) );
        accumulator -= ::serialize_uint128_t( 1 );
        serialize_check( accumulator == max64 );
    }

    // increment and decrement, both forms, across the lane boundary
    {
        ::serialize_uint128_t value( 0xFFFFFFFFFFFFFFFFULL );
        serialize_check( value++ == ::serialize_uint128_t( 0xFFFFFFFFFFFFFFFFULL ) );             // post returns the value before
        serialize_check( value == uint128_emulated( 1, 0 ) );
        serialize_check( ++value == uint128_emulated( 1, 1 ) );                             // pre returns the value after
        serialize_check( value-- == uint128_emulated( 1, 1 ) );
        serialize_check( --value == ::serialize_uint128_t( 0xFFFFFFFFFFFFFFFFULL ) );
    }

    // multiplication: lane crossing products with known answers
    {
        const ::serialize_uint128_t two_to_32( uint64_t( 1 ) << 32 );
        const ::serialize_uint128_t max64( 0xFFFFFFFFFFFFFFFFULL );
        const ::serialize_uint128_t all_ones = uint128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL );
        serialize_check( ::serialize_uint128_t( 3 ) * ::serialize_uint128_t( 5 ) == ::serialize_uint128_t( 15 ) );
        serialize_check( two_to_32 * two_to_32 == uint128_emulated( 1, 0 ) );                                       // 2^64 crosses into the high lane
        serialize_check( max64 * max64 == uint128_emulated( 0xFFFFFFFFFFFFFFFEULL, 1 ) );                           // 2^128 - 2^65 + 1
        serialize_check( uint128_emulated( 1, 0 ) * ::serialize_uint128_t( 5 ) == uint128_emulated( 5, 0 ) );             // the high lane path
        serialize_check( all_ones * all_ones == ::serialize_uint128_t( 1 ) );                                             // ( 2^128 - 1 )^2 mod 2^128
        serialize_check( ::serialize_uint128_t( 65536ULL ) * ::serialize_uint128_t( -140737488355327LL ) == uint128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0x8000000000010000ULL ) );
        serialize_check( ::serialize_uint128_t( -140737488355327LL ) * ::serialize_uint128_t( 65536ULL ) == uint128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0x8000000000010000ULL ) );

        ::serialize_uint128_t accumulator( 3 );
        accumulator *= ::serialize_uint128_t( 5 );
        serialize_check( accumulator == ::serialize_uint128_t( 15 ) );
    }

    // division and modulo: the small fast path, wide dividends, wide divisors, and the
    // TOTALITY of division by zero — the operation is undefined and these pin only that it
    // returns rather than traps, never that the value is a contract
    {
        const ::serialize_uint128_t all_ones = uint128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL );
        serialize_check( ::serialize_uint128_t( 100 ) / ::serialize_uint128_t( 7 ) == ::serialize_uint128_t( 14 ) );
        serialize_check( ::serialize_uint128_t( 100 ) % ::serialize_uint128_t( 7 ) == ::serialize_uint128_t( 2 ) );
        serialize_check( uint128_emulated( 1, 7 ) / ::serialize_uint128_t( 16 ) == ::serialize_uint128_t( uint64_t( 1 ) << 60 ) );      // 2^64 + 7 over 16
        serialize_check( uint128_emulated( 1, 7 ) % ::serialize_uint128_t( 16 ) == ::serialize_uint128_t( 7 ) );
        serialize_check( uint128_emulated( uint64_t( 1 ) << 63, 0 ) / uint128_emulated( 1, 0 ) == ::serialize_uint128_t( uint64_t( 1 ) << 63 ) );     // 2^127 over 2^64
        serialize_check( all_ones / ::serialize_uint128_t( 3 ) == uint128_emulated( 0x5555555555555555ULL, 0x5555555555555555ULL ) );
        serialize_check( all_ones % ::serialize_uint128_t( 3 ) == ::serialize_uint128_t( 0 ) );
        serialize_check( ::serialize_uint128_t( 7 ) / uint128_emulated( 1, 0 ) == ::serialize_uint128_t( 0 ) );                 // dividend below divisor
        serialize_check( ::serialize_uint128_t( 7 ) % uint128_emulated( 1, 0 ) == ::serialize_uint128_t( 7 ) );
        serialize_check( all_ones / ::serialize_uint128_t( 0 ) == ::serialize_uint128_t( 0 ) );                                 // by zero is UNDEFINED: this pins totality, not a value contract
        serialize_check( all_ones % ::serialize_uint128_t( 0 ) == ::serialize_uint128_t( 0 ) );

        ::serialize_uint128_t accumulator( 100 );
        accumulator /= ::serialize_uint128_t( 7 );
        serialize_check( accumulator == ::serialize_uint128_t( 14 ) );
        accumulator = ::serialize_uint128_t( 100 );
        accumulator %= ::serialize_uint128_t( 7 );
        serialize_check( accumulator == ::serialize_uint128_t( 2 ) );
    }

    // bitwise operators work lane by lane
    {
        const ::serialize_uint128_t a = uint128_emulated( 0xF0F0F0F0F0F0F0F0ULL, 0xAAAAAAAAAAAAAAAAULL );
        const ::serialize_uint128_t b = uint128_emulated( 0xFF00FF00FF00FF00ULL, 0xCCCCCCCCCCCCCCCCULL );
        serialize_check( ( a & b ) == uint128_emulated( 0xF000F000F000F000ULL, 0x8888888888888888ULL ) );
        serialize_check( ( a | b ) == uint128_emulated( 0xFFF0FFF0FFF0FFF0ULL, 0xEEEEEEEEEEEEEEEEULL ) );
        serialize_check( ( a ^ b ) == uint128_emulated( 0x0FF00FF00FF00FF0ULL, 0x6666666666666666ULL ) );
        serialize_check( ~a == uint128_emulated( 0x0F0F0F0F0F0F0F0FULL, 0x5555555555555555ULL ) );

        ::serialize_uint128_t accumulator = a;
        accumulator &= b;
        serialize_check( accumulator == ( a & b ) );
        accumulator = a;
        accumulator |= b;
        serialize_check( accumulator == ( a | b ) );
        accumulator = a;
        accumulator ^= b;
        serialize_check( accumulator == ( a ^ b ) );
        accumulator = a;
        accumulator <<= 64;
        serialize_check( accumulator == ( a << 64 ) );
        accumulator = a;
        accumulator >>= 64;
        serialize_check( accumulator == ( a >> 64 ) );
    }

    // unary plus is the identity, unary minus is two's complement negation
    {
        const ::serialize_uint128_t value = uint128_emulated( hi, lo );
        serialize_check( +value == value );
        serialize_check( -::serialize_uint128_t( 0 ) == ::serialize_uint128_t( 0 ) );
        serialize_check( -::serialize_uint128_t( 1 ) == uint128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL ) );
        serialize_check( -value + value == ::serialize_uint128_t( 0 ) );
    }
}

inline ::serialize_int128_t int128_emulated( uint64_t hi, uint64_t lo )
{
    ::serialize_int128_t result( 0 );
    result.hi = hi;
    result.lo = lo;
    return result;
}

inline void test_int128_emulation()
{
    // known answer checks for the emulated signed 128 bit integer, unguarded so they run on every
    // platform. the signed type is a thin two's complement layer over the unsigned lanes, so these
    // concentrate on the signed specific pieces: sign extension, signed ordering, the arithmetic
    // right shift, division sign quadrants, and the documented edge choices.

    const ::serialize_int128_t int128_min = int128_emulated( 0x8000000000000000ULL, 0 );
    const ::serialize_int128_t int128_max = int128_emulated( 0x7FFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL );

    // the int64_t constructor sign extends into the high lane; the explicit conversion truncates
    // back to the low lane; the unsigned conversions preserve the bit pattern both ways
    {
        serialize_check( ::serialize_int128_t( -1 ) == int128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL ) );
        serialize_check( ::serialize_int128_t( INT64_MIN ) == int128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0x8000000000000000ULL ) );
        serialize_check( ::serialize_int128_t( INT64_MAX ) == int128_emulated( 0, 0x7FFFFFFFFFFFFFFFULL ) );
        serialize_check( ::serialize_int128_t( 1 ) == int128_emulated( 0, 1 ) );
        serialize_check( int64_t( ::serialize_int128_t( -5 ) ) == -5 );
        serialize_check( int64_t( ::serialize_int128_t( INT64_MIN ) ) == INT64_MIN );

        // unsigned sources are value preserving with a zero high lane, exactly like native: a
        // uint64 with the top bit set stays a large positive value, it does NOT wrap negative.
        // these are the exact cross signed cases that diverged before the per-type constructors.
        serialize_check( ::serialize_int128_t( uint64_t( 1 ) << 63 ) == int128_emulated( 0, 0x8000000000000000ULL ) );
        serialize_check( ::serialize_int128_t( uint64_t( 1 ) << 63 ) > ::serialize_int128_t( 0 ) );
        serialize_check( ::serialize_int128_t( UINT64_MAX ) == int128_emulated( 0, 0xFFFFFFFFFFFFFFFFULL ) );
        serialize_check( ::serialize_int128_t( UINT64_MAX ) > ::serialize_int128_t( 0 ) );
        serialize_check( ::serialize_int128_t( -5 ) == int128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFBULL ) );     // int: sign extends
        serialize_check( ::serialize_int128_t( 3000000000U ) == int128_emulated( 0, 3000000000ULL ) );                        // unsigned: zero extends

        const ::serialize_uint128_t bit_pattern = ::serialize_uint128_t( ::serialize_int128_t( -1 ) );
        serialize_check( bit_pattern.lo == 0xFFFFFFFFFFFFFFFFULL && bit_pattern.hi == 0xFFFFFFFFFFFFFFFFULL );
        serialize_check( ::serialize_int128_t( bit_pattern ) == ::serialize_int128_t( -1 ) );
    }

    // signed ordering: negatives below positives, the high lane compares signed, the low lane
    // breaks ties unsigned
    {
        serialize_check( ::serialize_int128_t( -1 ) < ::serialize_int128_t( 0 ) );
        serialize_check( ::serialize_int128_t( 0 ) < ::serialize_int128_t( 1 ) );
        serialize_check( int128_min < ::serialize_int128_t( INT64_MIN ) );
        serialize_check( int128_min < ::serialize_int128_t( -1 ) );
        serialize_check( int128_max > ::serialize_int128_t( INT64_MAX ) );
        serialize_check( int128_min < int128_max );
        serialize_check( int128_emulated( 0xFFFFFFFFFFFFFFFFULL, 5 ) < int128_emulated( 0xFFFFFFFFFFFFFFFFULL, 7 ) );       // low lane tiebreak among negatives
        serialize_check( ::serialize_int128_t( -3 ) <= ::serialize_int128_t( -3 ) && ::serialize_int128_t( -3 ) >= ::serialize_int128_t( -3 ) );
        serialize_check( ::serialize_int128_t( -3 ) != ::serialize_int128_t( 3 ) );
        serialize_check( !( ::serialize_int128_t( 1 ) < ::serialize_int128_t( -1 ) ) );
    }

    // addition, subtraction and multiplication with mixed signs, and the documented wrap
    {
        serialize_check( ::serialize_int128_t( -3 ) + ::serialize_int128_t( 5 ) == ::serialize_int128_t( 2 ) );
        serialize_check( ::serialize_int128_t( 3 ) - ::serialize_int128_t( 5 ) == ::serialize_int128_t( -2 ) );
        serialize_check( ::serialize_int128_t( -3 ) * ::serialize_int128_t( 5 ) == ::serialize_int128_t( -15 ) );
        serialize_check( ::serialize_int128_t( -3 ) * ::serialize_int128_t( -5 ) == ::serialize_int128_t( 15 ) );
        serialize_check( int128_max + ::serialize_int128_t( 1 ) == int128_min );                          // wraps two's complement, documented
        serialize_check( int128_min - ::serialize_int128_t( 1 ) == int128_max );
        serialize_check( ::serialize_int128_t( INT64_MAX ) * ::serialize_int128_t( 4 ) == int128_emulated( 1, 0xFFFFFFFFFFFFFFFCULL ) );        // crosses the lane boundary
    }

    // the arithmetic right shift fills with the sign: edges 0, 1, 63, 64, 65, 127 and out of range
    {
        serialize_check( ( int128_min >> 0 ) == int128_min );
        serialize_check( ( int128_min >> 1 ) == int128_emulated( 0xC000000000000000ULL, 0 ) );
        serialize_check( ( int128_min >> 63 ) == int128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0 ) );                             // -2^64
        serialize_check( ( int128_min >> 64 ) == ::serialize_int128_t( INT64_MIN ) );
        serialize_check( ( int128_min >> 65 ) == ::serialize_int128_t( INT64_MIN / 2 ) );
        serialize_check( ( int128_min >> 127 ) == ::serialize_int128_t( -1 ) );
        serialize_check( ( int128_min >> 128 ) == ::serialize_int128_t( -1 ) );                           // all sign bits, documented
        serialize_check( ( int128_min >> 200 ) == ::serialize_int128_t( -1 ) );
        serialize_check( ( ::serialize_int128_t( -7 ) >> 1 ) == ::serialize_int128_t( -4 ) );                   // arithmetic shift rounds toward negative infinity
        serialize_check( ( int128_max >> 127 ) == ::serialize_int128_t( 0 ) );
        serialize_check( ( int128_max >> 128 ) == ::serialize_int128_t( 0 ) );                            // non negative: sign fill is zero
        serialize_check( ( ( ::serialize_int128_t( 1 ) << 100 ) >> 100 ) == ::serialize_int128_t( 1 ) );
    }

    // the left shift moves the bit pattern like hardware: negative values included
    {
        serialize_check( ( ::serialize_int128_t( -1 ) << 1 ) == ::serialize_int128_t( -2 ) );
        serialize_check( ( ::serialize_int128_t( -1 ) << 64 ) == int128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0 ) );
        serialize_check( ( ::serialize_int128_t( 1 ) << 127 ) == int128_min );
        serialize_check( ( ::serialize_int128_t( -1 ) << 128 ) == ::serialize_int128_t( 0 ) );                  // out of range yields zero, documented
    }

    // division and modulo: all four sign quadrants, truncation toward zero, the remainder sign
    // follows the dividend, and the documented edge choices
    {
        serialize_check( ::serialize_int128_t( 7 ) / ::serialize_int128_t( 3 ) == ::serialize_int128_t( 2 ) );
        serialize_check( ::serialize_int128_t( 7 ) % ::serialize_int128_t( 3 ) == ::serialize_int128_t( 1 ) );
        serialize_check( ::serialize_int128_t( -7 ) / ::serialize_int128_t( 3 ) == ::serialize_int128_t( -2 ) );
        serialize_check( ::serialize_int128_t( -7 ) % ::serialize_int128_t( 3 ) == ::serialize_int128_t( -1 ) );
        serialize_check( ::serialize_int128_t( 7 ) / ::serialize_int128_t( -3 ) == ::serialize_int128_t( -2 ) );
        serialize_check( ::serialize_int128_t( 7 ) % ::serialize_int128_t( -3 ) == ::serialize_int128_t( 1 ) );
        serialize_check( ::serialize_int128_t( -7 ) / ::serialize_int128_t( -3 ) == ::serialize_int128_t( 2 ) );
        serialize_check( ::serialize_int128_t( -7 ) % ::serialize_int128_t( -3 ) == ::serialize_int128_t( -1 ) );
        serialize_check( ::serialize_int128_t( -1 ) / ::serialize_int128_t( 2 ) == ::serialize_int128_t( 0 ) );       // truncation toward zero, not the floor
        serialize_check( ::serialize_int128_t( -1 ) % ::serialize_int128_t( 2 ) == ::serialize_int128_t( -1 ) );
        serialize_check( int128_min / ::serialize_int128_t( 2 ) == int128_emulated( 0xC000000000000000ULL, 0 ) );
        serialize_check( int128_min / ::serialize_int128_t( 1 ) == int128_min );
        serialize_check( int128_min / ::serialize_int128_t( -1 ) == int128_min );                         // the one overflowing case wraps, documented
        serialize_check( int128_min % ::serialize_int128_t( -1 ) == ::serialize_int128_t( 0 ) );
        serialize_check( int128_max / ::serialize_int128_t( 0 ) == ::serialize_int128_t( 0 ) );                 // by zero is UNDEFINED: this pins totality, not a value contract
        serialize_check( int128_max % ::serialize_int128_t( 0 ) == ::serialize_int128_t( 0 ) );
    }

    // unary minus is two's complement negation; ~ and the bitwise operators work on the pattern
    {
        serialize_check( -::serialize_int128_t( 5 ) == ::serialize_int128_t( -5 ) );
        serialize_check( -::serialize_int128_t( -5 ) == ::serialize_int128_t( 5 ) );
        serialize_check( -int128_min == int128_min );                                               // -INT128_MIN wraps to itself, documented
        serialize_check( +::serialize_int128_t( -5 ) == ::serialize_int128_t( -5 ) );
        serialize_check( ~::serialize_int128_t( 0 ) == ::serialize_int128_t( -1 ) );
        serialize_check( ( ::serialize_int128_t( -1 ) & ::serialize_int128_t( 5 ) ) == ::serialize_int128_t( 5 ) );
        serialize_check( ( ::serialize_int128_t( 0 ) | ::serialize_int128_t( -1 ) ) == ::serialize_int128_t( -1 ) );
        serialize_check( ( ::serialize_int128_t( -1 ) ^ ::serialize_int128_t( -1 ) ) == ::serialize_int128_t( 0 ) );
    }

    // increment and decrement, both forms, across zero and across the lane boundary
    {
        ::serialize_int128_t value( -1 );
        serialize_check( ++value == ::serialize_int128_t( 0 ) );
        serialize_check( value++ == ::serialize_int128_t( 0 ) );
        serialize_check( value == ::serialize_int128_t( 1 ) );
        serialize_check( --value == ::serialize_int128_t( 0 ) );
        serialize_check( value-- == ::serialize_int128_t( 0 ) );
        serialize_check( value == ::serialize_int128_t( -1 ) );

        ::serialize_int128_t boundary = int128_emulated( 0, 0xFFFFFFFFFFFFFFFFULL );                      // 2^64 - 1
        serialize_check( ++boundary == int128_emulated( 1, 0 ) );

        ::serialize_int128_t accumulator( -10 );
        accumulator += ::serialize_int128_t( 4 );  serialize_check( accumulator == ::serialize_int128_t( -6 ) );
        accumulator -= ::serialize_int128_t( -6 ); serialize_check( accumulator == ::serialize_int128_t( 0 ) );
        accumulator = ::serialize_int128_t( -3 );
        accumulator *= ::serialize_int128_t( -3 ); serialize_check( accumulator == ::serialize_int128_t( 9 ) );
        accumulator /= ::serialize_int128_t( -2 ); serialize_check( accumulator == ::serialize_int128_t( -4 ) );
        accumulator %= ::serialize_int128_t( 3 );  serialize_check( accumulator == ::serialize_int128_t( -1 ) );
        accumulator <<= 64;                  serialize_check( accumulator == int128_emulated( 0xFFFFFFFFFFFFFFFFULL, 0 ) );
        accumulator >>= 64;                  serialize_check( accumulator == ::serialize_int128_t( -1 ) );
        accumulator &= ::serialize_int128_t( 6 );  serialize_check( accumulator == ::serialize_int128_t( 6 ) );
        accumulator |= ::serialize_int128_t( 1 );  serialize_check( accumulator == ::serialize_int128_t( 7 ) );
        accumulator ^= ::serialize_int128_t( -1 ); serialize_check( accumulator == ::serialize_int128_t( -8 ) );
    }
}

#if defined(__SIZEOF_INT128__)

inline serialize::uint128_t uint128_native_from_emulated( ::serialize_uint128_t value )
{
    return ( serialize::uint128_t( value.hi ) << 64 ) | value.lo;
}

inline void check_uint128_agree( ::serialize_uint128_t emulated, serialize::uint128_t native )
{
    serialize_check( emulated.lo == uint64_t( native ) );
    serialize_check( emulated.hi == uint64_t( native >> 64 ) );
}

inline void test_uint128_differential()
{
    // where native __int128 exists, the emulated type is proven against it operator by operator:
    // a fixed seed LCG generates operand pairs, and every operator must agree exactly. this is
    // the test that keeps the sibling copies of the emulation block honest — drift fails loudly.

    uint64_t lcg = 0x123456789ABCDEF0ULL;

    #define serialize_test_next_lcg() ( lcg = lcg * 6364136223846793005ULL + 1442695040888963407ULL )

    for ( int i = 0; i < 400; i++ )
    {
        uint64_t a_hi = serialize_test_next_lcg();
        uint64_t a_lo = serialize_test_next_lcg();
        uint64_t b_hi = serialize_test_next_lcg();
        uint64_t b_lo = serialize_test_next_lcg();

        // bias some operands toward the interesting edges: empty lanes, saturated lanes, equal operands
        switch ( i % 8 )
        {
            case 1: a_hi = 0; break;
            case 2: a_lo = 0; break;
            case 3: b_hi = 0; break;
            case 4: b_lo = 0; break;
            case 5: a_hi = 0xFFFFFFFFFFFFFFFFULL; a_lo = 0xFFFFFFFFFFFFFFFFULL; break;
            case 6: b_hi = 0; b_lo = uint64_t( 1 ) << ( i % 63 ); break;                    // powers of two divide cleanly
            case 7: b_hi = a_hi; b_lo = a_lo; break;
            default: break;
        }

        const ::serialize_uint128_t ea = uint128_emulated( a_hi, a_lo );
        const ::serialize_uint128_t eb = uint128_emulated( b_hi, b_lo );
        const serialize::uint128_t na = ( serialize::uint128_t( a_hi ) << 64 ) | a_lo;
        const serialize::uint128_t nb = ( serialize::uint128_t( b_hi ) << 64 ) | b_lo;

        check_uint128_agree( ea + eb, na + nb );
        check_uint128_agree( ea - eb, na - nb );
        check_uint128_agree( ea * eb, na * nb );
        check_uint128_agree( ea & eb, na & nb );
        check_uint128_agree( ea | eb, na | nb );
        check_uint128_agree( ea ^ eb, na ^ nb );
        check_uint128_agree( ~ea, ~na );
        check_uint128_agree( -ea, serialize::uint128_t( 0 ) - na );
        check_uint128_agree( +ea, na );

        if ( eb != ::serialize_uint128_t( 0 ) )
        {
            check_uint128_agree( ea / eb, na / nb );            // zero divisors are excluded PERMANENTLY: by zero is undefined on both sides and native hardware disagrees with itself (arm64 x/0 is 0 but x%0 is the dividend; x86-64 traps), so agreement is not a property either side can promise. Totality is pinned in test_uint128_emulation instead
            check_uint128_agree( ea % eb, na % nb );
        }

        const int shift = int( b_lo % 128 );                    // native shifts of 128 or more are undefined; the emulated choice is pinned in test_uint128_emulation
        check_uint128_agree( ea << shift, na << shift );
        check_uint128_agree( ea >> shift, na >> shift );

        serialize_check( ( ea == eb ) == ( na == nb ) );
        serialize_check( ( ea != eb ) == ( na != nb ) );
        serialize_check( ( ea <  eb ) == ( na <  nb ) );
        serialize_check( ( ea >  eb ) == ( na >  nb ) );
        serialize_check( ( ea <= eb ) == ( na <= nb ) );
        serialize_check( ( ea >= eb ) == ( na >= nb ) );

        // construction agreement from both signednesses of the drawn lanes
        check_uint128_agree( ::serialize_uint128_t( a_lo ), serialize::uint128_t( a_lo ) );
        check_uint128_agree( ::serialize_uint128_t( int64_t( a_lo ) ), serialize::uint128_t( int64_t( a_lo ) ) );

        ::serialize_uint128_t emulated_accumulator = ea;
        serialize::uint128_t native_accumulator = na;
        check_uint128_agree( ++emulated_accumulator, ++native_accumulator );
        check_uint128_agree( emulated_accumulator++, native_accumulator++ );
        check_uint128_agree( emulated_accumulator, native_accumulator );
        check_uint128_agree( --emulated_accumulator, --native_accumulator );
        check_uint128_agree( emulated_accumulator--, native_accumulator-- );
        check_uint128_agree( emulated_accumulator, native_accumulator );

        emulated_accumulator = ea;
        native_accumulator = na;
        emulated_accumulator += eb; native_accumulator += nb; check_uint128_agree( emulated_accumulator, native_accumulator );
        emulated_accumulator -= eb; native_accumulator -= nb; check_uint128_agree( emulated_accumulator, native_accumulator );
        emulated_accumulator *= eb; native_accumulator *= nb; check_uint128_agree( emulated_accumulator, native_accumulator );
        emulated_accumulator &= eb; native_accumulator &= nb; check_uint128_agree( emulated_accumulator, native_accumulator );
        emulated_accumulator |= eb; native_accumulator |= nb; check_uint128_agree( emulated_accumulator, native_accumulator );
        emulated_accumulator ^= eb; native_accumulator ^= nb; check_uint128_agree( emulated_accumulator, native_accumulator );
        emulated_accumulator <<= shift; native_accumulator <<= shift; check_uint128_agree( emulated_accumulator, native_accumulator );
        emulated_accumulator >>= shift; native_accumulator >>= shift; check_uint128_agree( emulated_accumulator, native_accumulator );
        if ( eb != ::serialize_uint128_t( 0 ) )
        {
            emulated_accumulator = ea; native_accumulator = na;
            emulated_accumulator /= eb; native_accumulator /= nb; check_uint128_agree( emulated_accumulator, native_accumulator );
            emulated_accumulator = ea; native_accumulator = na;
            emulated_accumulator %= eb; native_accumulator %= nb; check_uint128_agree( emulated_accumulator, native_accumulator );
        }
    }

    #undef serialize_test_next_lcg

    // construction differential: the exact cross signed cases the audit proved uncovered.
    // identical source expressions must construct identical values in both representations.
    {
        check_uint128_agree( ::serialize_uint128_t( int64_t( -1 ) ),       serialize::uint128_t( int64_t( -1 ) ) );
        check_uint128_agree( ::serialize_uint128_t( INT64_MIN ),           serialize::uint128_t( INT64_MIN ) );
        check_uint128_agree( ::serialize_uint128_t( uint64_t( 1 ) << 63 ), serialize::uint128_t( uint64_t( 1 ) << 63 ) );
        check_uint128_agree( ::serialize_uint128_t( UINT64_MAX ),          serialize::uint128_t( UINT64_MAX ) );
        check_uint128_agree( ::serialize_uint128_t( -5 ),                  serialize::uint128_t( -5 ) );
        check_uint128_agree( ::serialize_uint128_t( 3000000000U ),         serialize::uint128_t( 3000000000U ) );
    }

    // cross representation wire identity: the emulated type and native __int128 must produce
    // byte identical wire through serialize_uint128, and each must read the other's bytes back
    // exactly. this is what makes the emulation a drop in replacement on compilers without
    // native 128 bit support.
    {
        const uint64_t lanes[][2] =                             // { hi, lo }
        {
            { 0, 0 },
            { 0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL },
            { 0xFFFFFFFFFFFFFFFFULL, 0 },                                       // high half only
            { 0, 0xFFFFFFFFFFFFFFFFULL },                                       // low half only
            { 0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL },                   // distinct halves
        };

        for ( int i = 0; i < (int) ( sizeof( lanes ) / sizeof( lanes[0] ) ); i++ )
        {
            ::serialize_uint128_t emulated = uint128_emulated( lanes[i][0], lanes[i][1] );
            serialize::uint128_t native = uint128_native_from_emulated( emulated );

            uint8_t emulated_buffer[16 + 8] = { 0 };            // + 8: read buffer allocations extend 8 bytes past the data
            serialize::WriteStream emulatedStream( emulated_buffer, 16 );
            serialize_check( serialize::serialize_uint128_internal( emulatedStream, emulated ) == true );
            emulatedStream.Flush();

            uint8_t native_buffer[16 + 8] = { 0 };
            serialize::WriteStream nativeStream( native_buffer, 16 );
            serialize_check( serialize::serialize_uint128_internal( nativeStream, native ) == true );
            nativeStream.Flush();

            serialize_check( emulatedStream.GetBitsProcessed() == nativeStream.GetBitsProcessed() );
            serialize_check( memcmp( emulated_buffer, native_buffer, 16 ) == 0 );

            // read the native bytes back through the emulated type
            serialize::ReadStream readStream( native_buffer, 16 );
            ::serialize_uint128_t read_back( 0 );
            serialize_check( serialize::serialize_uint128_internal( readStream, read_back ) == true );
            serialize_check( read_back == uint128_emulated( lanes[i][0], lanes[i][1] ) );
        }
    }
}

inline serialize::int128_t int128_native_from_emulated( ::serialize_int128_t value )
{
    return serialize::int128_t( ( serialize::uint128_t( value.hi ) << 64 ) | value.lo );
}

inline void check_int128_agree( ::serialize_int128_t emulated, serialize::int128_t native )
{
    serialize_check( emulated.lo == uint64_t( serialize::uint128_t( native ) ) );
    serialize_check( emulated.hi == uint64_t( serialize::uint128_t( native ) >> 64 ) );
}

inline void test_int128_differential()
{
    // the signed counterpart of test_uint128_differential: a fixed seed LCG generates operand
    // pairs biased toward the sign boundaries, and every operator must agree exactly with native
    // signed __int128. where the native operation would be undefined behavior — signed overflow
    // in + - * << and unary minus — the native expectation is computed in the unsigned domain,
    // which is the defined spelling of the two's complement wrap the emulation implements.

    const serialize::int128_t native_int128_min = serialize::int128_t( serialize::uint128_t( 1 ) << 127 );

    uint64_t lcg = 0xFEDCBA9876543210ULL;

    #define serialize_test_next_lcg() ( lcg = lcg * 6364136223846793005ULL + 1442695040888963407ULL )

    for ( int i = 0; i < 400; i++ )
    {
        uint64_t a_hi = serialize_test_next_lcg();
        uint64_t a_lo = serialize_test_next_lcg();
        uint64_t b_hi = serialize_test_next_lcg();
        uint64_t b_lo = serialize_test_next_lcg();

        // bias operands toward the sign boundaries: zero, ±1, INT64_MIN/MAX sign extended,
        // INT128_MIN/MAX, negated and equal pairs
        switch ( i % 10 )
        {
            case 1: a_hi = 0; a_lo = 0; break;
            case 2: a_hi = 0xFFFFFFFFFFFFFFFFULL; a_lo = 0xFFFFFFFFFFFFFFFFULL; break;              // -1
            case 3: a_hi = 0xFFFFFFFFFFFFFFFFULL; a_lo = 0x8000000000000000ULL; break;              // INT64_MIN sign extended
            case 4: a_hi = 0; a_lo = 0x7FFFFFFFFFFFFFFFULL; break;                                  // INT64_MAX
            case 5: a_hi = 0x8000000000000000ULL; a_lo = 0; break;                                  // INT128_MIN
            case 6: a_hi = 0x7FFFFFFFFFFFFFFFULL; a_lo = 0xFFFFFFFFFFFFFFFFULL; break;              // INT128_MAX
            case 7: b_hi = 0xFFFFFFFFFFFFFFFFULL; b_lo = 0xFFFFFFFFFFFFFFFFULL; break;              // -1: the overflowing divisor
            case 8: b_hi = ~a_hi; b_lo = ~a_lo; break;                                              // ~a: b = -a - 1, mixed signs
            case 9: b_hi = a_hi; b_lo = a_lo; break;
            default: break;
        }

        const ::serialize_int128_t ea = int128_emulated( a_hi, a_lo );
        const ::serialize_int128_t eb = int128_emulated( b_hi, b_lo );
        const serialize::uint128_t ua = ( serialize::uint128_t( a_hi ) << 64 ) | a_lo;
        const serialize::uint128_t ub = ( serialize::uint128_t( b_hi ) << 64 ) | b_lo;
        const serialize::int128_t na = serialize::int128_t( ua );
        const serialize::int128_t nb = serialize::int128_t( ub );

        // + - * and unary minus: native expectations via the unsigned domain, avoiding native
        // signed overflow, which is undefined behavior. the wrap is the semantics under test.
        check_int128_agree( ea + eb, serialize::int128_t( ua + ub ) );
        check_int128_agree( ea - eb, serialize::int128_t( ua - ub ) );
        check_int128_agree( ea * eb, serialize::int128_t( ua * ub ) );
        check_int128_agree( -ea, serialize::int128_t( serialize::uint128_t( 0 ) - ua ) );
        check_int128_agree( +ea, na );

        check_int128_agree( ea & eb, na & nb );
        check_int128_agree( ea | eb, na | nb );
        check_int128_agree( ea ^ eb, na ^ nb );
        check_int128_agree( ~ea, ~na );

        if ( nb != 0 && ! ( na == native_int128_min && nb == -1 ) )
        {
            check_int128_agree( ea / eb, na / nb );         // the excluded case is native undefined behavior; the emulated wrap is pinned in test_int128_emulation
            check_int128_agree( ea % eb, na % nb );
        }

        const int shift = int( b_lo % 128 );                // native shifts of 128 or more are undefined; the emulated choice is pinned in test_int128_emulation
        check_int128_agree( ea >> shift, na >> shift );                                             // native >> on negatives is the arithmetic shift on every target compiler
        check_int128_agree( ea << shift, serialize::int128_t( ua << shift ) );                      // native << on negatives is undefined pre C++20: the unsigned domain is the defined spelling

        serialize_check( ( ea == eb ) == ( na == nb ) );
        serialize_check( ( ea != eb ) == ( na != nb ) );
        serialize_check( ( ea <  eb ) == ( na <  nb ) );
        serialize_check( ( ea >  eb ) == ( na >  nb ) );
        serialize_check( ( ea <= eb ) == ( na <= nb ) );
        serialize_check( ( ea >= eb ) == ( na >= nb ) );

        // increments and decrements via the unsigned domain, since native ++ overflows at INT128_MAX
        ::serialize_int128_t incremented = ea;
        ++incremented;
        check_int128_agree( incremented, serialize::int128_t( ua + 1 ) );
        incremented--;
        check_int128_agree( incremented, na );
        ::serialize_int128_t decremented = ea;
        --decremented;
        check_int128_agree( decremented, serialize::int128_t( ua - 1 ) );

        // conversions: the sign extending and value preserving constructors and the truncating
        // conversion match native, from both signednesses of the drawn lane
        const int64_t seed64 = int64_t( a_lo );
        check_int128_agree( ::serialize_int128_t( seed64 ), serialize::int128_t( seed64 ) );
        check_int128_agree( ::serialize_int128_t( a_lo ), serialize::int128_t( a_lo ) );
        serialize_check( int64_t( ea ) == int64_t( uint64_t( ua ) ) );

        // compound forms via the unsigned domain where overflow could occur
        ::serialize_int128_t accumulator = ea;
        accumulator += eb; check_int128_agree( accumulator, serialize::int128_t( ua + ub ) );
        accumulator = ea;
        accumulator -= eb; check_int128_agree( accumulator, serialize::int128_t( ua - ub ) );
        accumulator = ea;
        accumulator *= eb; check_int128_agree( accumulator, serialize::int128_t( ua * ub ) );
        accumulator = ea;
        accumulator &= eb; check_int128_agree( accumulator, na & nb );
        accumulator = ea;
        accumulator |= eb; check_int128_agree( accumulator, na | nb );
        accumulator = ea;
        accumulator ^= eb; check_int128_agree( accumulator, na ^ nb );
        accumulator = ea;
        accumulator >>= shift; check_int128_agree( accumulator, na >> shift );
        accumulator = ea;
        accumulator <<= shift; check_int128_agree( accumulator, serialize::int128_t( ua << shift ) );
        if ( nb != 0 && ! ( na == native_int128_min && nb == -1 ) )
        {
            accumulator = ea;
            accumulator /= eb; check_int128_agree( accumulator, na / nb );
            accumulator = ea;
            accumulator %= eb; check_int128_agree( accumulator, na % nb );
        }
    }

    #undef serialize_test_next_lcg

    // construction differential: the exact cross signed cases the audit proved uncovered.
    // identical source expressions must construct identical values in both representations.
    {
        check_int128_agree( ::serialize_int128_t( int64_t( -1 ) ),       serialize::int128_t( int64_t( -1 ) ) );
        check_int128_agree( ::serialize_int128_t( INT64_MIN ),           serialize::int128_t( INT64_MIN ) );
        check_int128_agree( ::serialize_int128_t( uint64_t( 1 ) << 63 ), serialize::int128_t( uint64_t( 1 ) << 63 ) );
        check_int128_agree( ::serialize_int128_t( UINT64_MAX ),          serialize::int128_t( UINT64_MAX ) );
        check_int128_agree( ::serialize_int128_t( -5 ),                  serialize::int128_t( -5 ) );
        check_int128_agree( ::serialize_int128_t( 3000000000U ),         serialize::int128_t( 3000000000U ) );
    }
}

#endif // #if defined(__SIZEOF_INT128__)

#if defined( SERIALIZE_HAS_COMPILE_TIME_SURFACE )

// Compile time surface tests. Every compile time form is held to the coverage of its runtime twin
// (round trip, boundary values, read side rejection, measure agreement), and to the wire identity
// property: given identical inputs, the compile time form must produce byte identical wire data to
// the runtime form. That property is what lets a code generator switch forms without a wire change.

// each helper drives the actual macro form under test, so the tests cover the macros as well as the templates

template <typename Stream> bool serialize_int_runtime_form( Stream & stream, int32_t & value, int32_t min, int32_t max )
{
    serialize_int( stream, value, min, max );
    return true;
}

template <typename Stream> bool serialize_int64_runtime_form( Stream & stream, int64_t & value, int64_t min, int64_t max )
{
    serialize_int64( stream, value, min, max );
    return true;
}

template <typename Stream> bool serialize_bits64_runtime_form( Stream & stream, uint64_t & value, int bits )
{
    serialize_bits( stream, value, bits );
    return true;
}

template <int32_t Min, int32_t Max, typename Stream> bool serialize_int_compile_time_form( Stream & stream, int32_t & value )
{
    serialize_int_compile_time( stream, value, Min, Max );
    return true;
}

template <int64_t Min, int64_t Max, typename Stream> bool serialize_int64_compile_time_form( Stream & stream, int64_t & value )
{
    serialize_int64_compile_time( stream, value, Min, Max );
    return true;
}

template <int Bits, typename Stream> bool serialize_bits_compile_time_form( Stream & stream, uint32_t & value )
{
    serialize_bits_compile_time( stream, value, Bits );
    return true;
}

template <int Bits, typename Stream> bool serialize_bits64_compile_time_form( Stream & stream, uint64_t & value )
{
    serialize_bits64_compile_time( stream, value, Bits );
    return true;
}

inline void test_compile_time_bits_required()
{
    // usable in template argument position by construction
    static_assert( serialize::bits_required64_constexpr( 0, 255 ) == 8, "must be a constant expression" );

    // agrees with the runtime bits_required across the 32 bit table
    serialize_check( serialize::bits_required64_constexpr( 0, 0 ) == 0 );
    serialize_check( serialize::bits_required64_constexpr( 0, 1 ) == 1 );
    serialize_check( serialize::bits_required64_constexpr( 0, 2 ) == 2 );
    serialize_check( serialize::bits_required64_constexpr( 0, 3 ) == 2 );
    serialize_check( serialize::bits_required64_constexpr( 0, 4 ) == 3 );
    serialize_check( serialize::bits_required64_constexpr( 0, 7 ) == 3 );
    serialize_check( serialize::bits_required64_constexpr( 0, 8 ) == 4 );
    serialize_check( serialize::bits_required64_constexpr( 0, 255 ) == 8 );
    serialize_check( serialize::bits_required64_constexpr( 0, 65535 ) == 16 );
    serialize_check( serialize::bits_required64_constexpr( 0, 4294967295ULL ) == 32 );

    // agrees with the runtime bits_required64 on 64 bit ranges
    serialize_check( serialize::bits_required64_constexpr( 0, 4294967296ULL ) == 33 );
    serialize_check( serialize::bits_required64_constexpr( 0, ( 1ULL << 40 ) ) == 41 );
    serialize_check( serialize::bits_required64_constexpr( 0, 0xFFFFFFFFFFFFFFFFULL ) == 64 );
    serialize_check( serialize::bits_required64_constexpr( uint64_t(INT64_MIN), uint64_t(INT64_MAX) ) == 64 );
    serialize_check( serialize::bits_required64_constexpr( uint64_t(-5000000000LL), uint64_t(+5000000000LL) ) == 34 );

    // sign extended int32 bounds wrap to the same difference as the uint32 runtime path
    serialize_check( serialize::bits_required64_constexpr( uint64_t( int64_t( -100 ) ), uint64_t( int64_t( +100 ) ) ) == serialize::bits_required( uint32_t( -100 ), uint32_t( +100 ) ) );
    serialize_check( serialize::bits_required64_constexpr( uint64_t( int64_t( INT32_MIN ) ), uint64_t( int64_t( INT32_MAX ) ) ) == 32 );

    // sweep agreement with the runtime form
    for ( uint32_t max = 0; max <= 1000; max++ )
    {
        serialize_check( serialize::bits_required64_constexpr( 0, max ) == serialize::bits_required( 0, max ) );
    }
}

template <int32_t Min, int32_t Max> inline void check_compile_time_int_range( const int32_t * values, int num_values )
{
    for ( int i = 0; i < num_values; i++ )
    {
        const int32_t value = values[i];

        // measure: both forms agree on cost
        serialize::MeasureStream measureRuntime;
        int32_t measure_value = value;
        serialize_check( serialize_int_runtime_form( measureRuntime, measure_value, Min, Max ) == true );
        serialize::MeasureStream measureCompileTime;
        measure_value = value;
        serialize_check( ( serialize_int_compile_time_form<Min, Max>( measureCompileTime, measure_value ) == true ) );
        serialize_check( measureRuntime.GetBitsProcessed() == measureCompileTime.GetBitsProcessed() );

        // write: the wire identity property, byte for byte
        uint8_t buffer_runtime[8 + 8] = { 0 };              // + 8: read buffer allocations extend 8 bytes past the data
        uint8_t buffer_compile_time[8 + 8] = { 0 };         // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeRuntime( buffer_runtime, 8 );
        int32_t write_value = value;
        serialize_check( serialize_int_runtime_form( writeRuntime, write_value, Min, Max ) == true );
        writeRuntime.Flush();

        serialize::WriteStream writeCompileTime( buffer_compile_time, 8 );
        write_value = value;
        serialize_check( ( serialize_int_compile_time_form<Min, Max>( writeCompileTime, write_value ) == true ) );
        writeCompileTime.Flush();

        serialize_check( writeRuntime.GetBitsProcessed() == writeCompileTime.GetBitsProcessed() );
        serialize_check( memcmp( buffer_runtime, buffer_compile_time, 8 ) == 0 );

        // round trip through the compile time form
        serialize::ReadStream readStream( buffer_compile_time, (int) writeCompileTime.GetBytesProcessed() );
        int32_t read_value = 0;
        serialize_check( ( serialize_int_compile_time_form<Min, Max>( readStream, read_value ) == true ) );
        serialize_check( read_value == value );

        // cross decode: runtime written bytes through the compile time form
        serialize::ReadStream crossStream( buffer_runtime, (int) writeRuntime.GetBytesProcessed() );
        read_value = 0;
        serialize_check( ( serialize_int_compile_time_form<Min, Max>( crossStream, read_value ) == true ) );
        serialize_check( read_value == value );
    }
}

inline void test_compile_time_int()
{
    {
        const int32_t values[] = { -100, -99, -37, 0, +1, +99, +100 };
        check_compile_time_int_range<-100, +100>( values, (int) ( sizeof(values) / sizeof(values[0]) ) );
    }

    {
        const int32_t values[] = { 0, 1, 255, 32768, 65534, 65535 };
        check_compile_time_int_range<0, 65535>( values, (int) ( sizeof(values) / sizeof(values[0]) ) );
    }

    // ranges wider than 2^31 overflow if [min,max] arithmetic is done signed (undefined behavior)
    {
        const int32_t values[] = { INT32_MIN, INT32_MIN + 1, -1, 0, +1, INT32_MAX - 1, INT32_MAX };
        check_compile_time_int_range<INT32_MIN, INT32_MAX>( values, (int) ( sizeof(values) / sizeof(values[0]) ) );
    }

    {
        const int32_t values[] = { -2000000000, -1, 0, +1000000000, +2000000000 };
        check_compile_time_int_range<-2000000000, +2000000000>( values, (int) ( sizeof(values) / sizeof(values[0]) ) );
    }
}

template <int64_t Min, int64_t Max> inline void check_compile_time_int64_range( const int64_t * values, int num_values )
{
    for ( int i = 0; i < num_values; i++ )
    {
        const int64_t value = values[i];

        // measure: both forms agree on cost
        serialize::MeasureStream measureRuntime;
        int64_t measure_value = value;
        serialize_check( serialize_int64_runtime_form( measureRuntime, measure_value, Min, Max ) == true );
        serialize::MeasureStream measureCompileTime;
        measure_value = value;
        serialize_check( ( serialize_int64_compile_time_form<Min, Max>( measureCompileTime, measure_value ) == true ) );
        serialize_check( measureRuntime.GetBitsProcessed() == measureCompileTime.GetBitsProcessed() );

        // write: the wire identity property, byte for byte
        uint8_t buffer_runtime[8 + 8] = { 0 };              // + 8: read buffer allocations extend 8 bytes past the data
        uint8_t buffer_compile_time[8 + 8] = { 0 };         // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeRuntime( buffer_runtime, 8 );
        int64_t write_value = value;
        serialize_check( serialize_int64_runtime_form( writeRuntime, write_value, Min, Max ) == true );
        writeRuntime.Flush();

        serialize::WriteStream writeCompileTime( buffer_compile_time, 8 );
        write_value = value;
        serialize_check( ( serialize_int64_compile_time_form<Min, Max>( writeCompileTime, write_value ) == true ) );
        writeCompileTime.Flush();

        serialize_check( writeRuntime.GetBitsProcessed() == writeCompileTime.GetBitsProcessed() );
        serialize_check( memcmp( buffer_runtime, buffer_compile_time, 8 ) == 0 );

        // round trip through the compile time form
        serialize::ReadStream readStream( buffer_compile_time, (int) writeCompileTime.GetBytesProcessed() );
        int64_t read_value = 0;
        serialize_check( ( serialize_int64_compile_time_form<Min, Max>( readStream, read_value ) == true ) );
        serialize_check( read_value == value );

        // cross decode: runtime written bytes through the compile time form
        serialize::ReadStream crossStream( buffer_runtime, (int) writeRuntime.GetBytesProcessed() );
        read_value = 0;
        serialize_check( ( serialize_int64_compile_time_form<Min, Max>( crossStream, read_value ) == true ) );
        serialize_check( read_value == value );
    }
}

inline void test_compile_time_int64()
{
    // small ranges use the single dword path
    {
        const int64_t values[] = { -100, -99, -1, 0, +1, +55, +99, +100 };
        check_compile_time_int64_range<-100, +100>( values, (int) ( sizeof(values) / sizeof(values[0]) ) );
    }

    // ranges spanning more than 32 bits use the two dword path
    {
        const int64_t values[] = { -5000000000LL, -5000000000LL + 1, -1, 0, +1, 4123456789LL, +5000000000LL - 1, +5000000000LL };
        check_compile_time_int64_range<-5000000000LL, +5000000000LL>( values, (int) ( sizeof(values) / sizeof(values[0]) ) );
    }

    // ranges wider than 2^63 overflow if [min,max] arithmetic is done signed (undefined behavior)
    {
        const int64_t values[] = { INT64_MIN, INT64_MIN + 1, -1, 0, +1, INT64_MAX - 1, INT64_MAX };
        check_compile_time_int64_range<INT64_MIN, INT64_MAX>( values, (int) ( sizeof(values) / sizeof(values[0]) ) );
    }

    // the single dword path uses the minimal number of bits, same as the runtime form
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        int64_t value = 55;
        serialize_check( ( serialize::SerializeInt64Const<-100, +100>( writeStream, value ) == true ) );
        writeStream.Flush();
        serialize_check( writeStream.GetBitsProcessed() == 8 );        // bits_required64(-100,100) == 8, same as the 32 bit path
    }
}

inline void test_compile_time_degenerate_range()
{
    // STANDARD.md defines min == max as a legal zero-bit degenerate ranged integer field, and the
    // compile time surface is wire identical to the runtime form. The field consumes no bits and the
    // value is recovered from the range alone.
    uint8_t buffer[16] = { 0 };

    // write: zero bits, and the next field starts at bit 0
    serialize::WriteStream writeStream( buffer, 16 );
    int32_t degenerate = 5;
    int32_t after = 3;
    serialize_check( ( serialize_int_compile_time_form<5, 5>( writeStream, degenerate ) == true ) );
    serialize_check( writeStream.GetBitsProcessed() == 0 );
    serialize_check( ( serialize::SerializeIntConst<0, 7>( writeStream, after ) == true ) );
    serialize_check( writeStream.GetBitsProcessed() == 3 );
    writeStream.Flush();

    // read: the value comes back from the range alone, consuming no bits
    serialize::ReadStream readStream( buffer, (int) writeStream.GetBytesProcessed() );
    int32_t read_degenerate = 0;
    int32_t read_after = 0;
    serialize_check( ( serialize_int_compile_time_form<5, 5>( readStream, read_degenerate ) == true ) );
    serialize_check( read_degenerate == 5 );
    serialize_check( readStream.GetBitsProcessed() == 0 );
    serialize_check( readStream.SerializeInteger( read_after, 0, 7 ) == true );
    serialize_check( read_after == 3 );

    // measure: zero bits
    serialize::MeasureStream measureStream;
    int32_t measured = 5;
    serialize_check( ( serialize_int_compile_time_form<5, 5>( measureStream, measured ) == true ) );
    serialize_check( measureStream.GetBitsProcessed() == 0 );

    // a failed stream still refuses the zero-bit read, leaving the destination unwritten
    {
        serialize::ReadStream failedStream( buffer, 0 );
        uint32_t past_end = 0;
        serialize_check( failedStream.SerializeBits( past_end, 8 ) == false );
        int32_t unchanged = -99;
        serialize_check( ( serialize_int_compile_time_form<5, 5>( failedStream, unchanged ) == false ) );
        serialize_check( unchanged == -99 );
    }

    // the 64 bit twin
    {
        serialize::WriteStream write64( buffer, 16 );
        int64_t degenerate64 = 5;
        serialize_check( ( serialize_int64_compile_time_form<5, 5>( write64, degenerate64 ) == true ) );
        serialize_check( write64.GetBitsProcessed() == 0 );
        write64.Flush();

        serialize::ReadStream read64( buffer, (int) write64.GetBytesProcessed() );
        int64_t read_degenerate64 = 0;
        serialize_check( ( serialize_int64_compile_time_form<5, 5>( read64, read_degenerate64 ) == true ) );
        serialize_check( read_degenerate64 == 5 );
        serialize_check( read64.GetBitsProcessed() == 0 );

        serialize::MeasureStream measure64;
        int64_t measured64 = 5;
        serialize_check( ( serialize_int64_compile_time_form<5, 5>( measure64, measured64 ) == true ) );
        serialize_check( measure64.GetBitsProcessed() == 0 );
    }
}

template <int Bits> inline void check_compile_time_bits_width()
{
    // ( ( 1 << ( Bits - 1 ) ) << 1 ) - 1 is the all ones value without shifting by the full width (undefined behavior at Bits == 32)
    const uint32_t max_value = uint32_t( ( ( uint64_t(1) << ( Bits - 1 ) ) << 1 ) - 1 );
    const uint32_t values[] = { 0, 1, max_value >> 1, max_value };

    for ( int i = 0; i < (int) ( sizeof(values) / sizeof(values[0]) ); i++ )
    {
        const uint32_t value = values[i];

        // measure: both forms agree on cost
        serialize::MeasureStream measureRuntime;
        uint64_t measure_value64 = value;
        serialize_check( serialize_bits64_runtime_form( measureRuntime, measure_value64, Bits ) == true );
        serialize::MeasureStream measureCompileTime;
        uint32_t measure_value = value;
        serialize_check( serialize_bits_compile_time_form<Bits>( measureCompileTime, measure_value ) == true );
        serialize_check( measureRuntime.GetBitsProcessed() == measureCompileTime.GetBitsProcessed() );

        // write: the wire identity property, byte for byte
        uint8_t buffer_runtime[8 + 8] = { 0 };              // + 8: read buffer allocations extend 8 bytes past the data
        uint8_t buffer_compile_time[8 + 8] = { 0 };         // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeRuntime( buffer_runtime, 8 );
        uint64_t write_value64 = value;
        serialize_check( serialize_bits64_runtime_form( writeRuntime, write_value64, Bits ) == true );
        writeRuntime.Flush();

        serialize::WriteStream writeCompileTime( buffer_compile_time, 8 );
        uint32_t write_value = value;
        serialize_check( serialize_bits_compile_time_form<Bits>( writeCompileTime, write_value ) == true );
        writeCompileTime.Flush();

        serialize_check( writeRuntime.GetBitsProcessed() == writeCompileTime.GetBitsProcessed() );
        serialize_check( memcmp( buffer_runtime, buffer_compile_time, 8 ) == 0 );

        // round trip through the compile time form
        serialize::ReadStream readStream( buffer_compile_time, (int) writeCompileTime.GetBytesProcessed() );
        uint32_t read_value = 0;
        serialize_check( serialize_bits_compile_time_form<Bits>( readStream, read_value ) == true );
        serialize_check( read_value == value );

        // cross decode: runtime written bytes through the compile time form
        serialize::ReadStream crossStream( buffer_runtime, (int) writeRuntime.GetBytesProcessed() );
        read_value = 0;
        serialize_check( serialize_bits_compile_time_form<Bits>( crossStream, read_value ) == true );
        serialize_check( read_value == value );
    }
}

template <int Bits> inline void check_compile_time_bits64_width()
{
    // ( ( 1 << ( Bits - 1 ) ) << 1 ) - 1 is the all ones value without shifting by the full width (undefined behavior at Bits == 64)
    const uint64_t max_value = ( ( uint64_t(1) << ( Bits - 1 ) ) << 1 ) - 1;
    const uint64_t values[] = { 0, 1, max_value >> 1, max_value };

    for ( int i = 0; i < (int) ( sizeof(values) / sizeof(values[0]) ); i++ )
    {
        const uint64_t value = values[i];

        // measure: both forms agree on cost
        serialize::MeasureStream measureRuntime;
        uint64_t measure_value = value;
        serialize_check( serialize_bits64_runtime_form( measureRuntime, measure_value, Bits ) == true );
        serialize::MeasureStream measureCompileTime;
        measure_value = value;
        serialize_check( serialize_bits64_compile_time_form<Bits>( measureCompileTime, measure_value ) == true );
        serialize_check( measureRuntime.GetBitsProcessed() == measureCompileTime.GetBitsProcessed() );

        // write: the wire identity property, byte for byte
        uint8_t buffer_runtime[8 + 8] = { 0 };              // + 8: read buffer allocations extend 8 bytes past the data
        uint8_t buffer_compile_time[8 + 8] = { 0 };         // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeRuntime( buffer_runtime, 8 );
        uint64_t write_value = value;
        serialize_check( serialize_bits64_runtime_form( writeRuntime, write_value, Bits ) == true );
        writeRuntime.Flush();

        serialize::WriteStream writeCompileTime( buffer_compile_time, 8 );
        write_value = value;
        serialize_check( serialize_bits64_compile_time_form<Bits>( writeCompileTime, write_value ) == true );
        writeCompileTime.Flush();

        serialize_check( writeRuntime.GetBitsProcessed() == writeCompileTime.GetBitsProcessed() );
        serialize_check( memcmp( buffer_runtime, buffer_compile_time, 8 ) == 0 );

        // round trip through the compile time form
        serialize::ReadStream readStream( buffer_compile_time, (int) writeCompileTime.GetBytesProcessed() );
        uint64_t read_value = 0;
        serialize_check( serialize_bits64_compile_time_form<Bits>( readStream, read_value ) == true );
        serialize_check( read_value == value );

        // cross decode: runtime written bytes through the compile time form
        serialize::ReadStream crossStream( buffer_runtime, (int) writeRuntime.GetBytesProcessed() );
        read_value = 0;
        serialize_check( serialize_bits64_compile_time_form<Bits>( crossStream, read_value ) == true );
        serialize_check( read_value == value );
    }
}

inline void test_compile_time_bits()
{
    check_compile_time_bits_width<1>();
    check_compile_time_bits_width<2>();
    check_compile_time_bits_width<7>();
    check_compile_time_bits_width<8>();
    check_compile_time_bits_width<13>();
    check_compile_time_bits_width<23>();
    check_compile_time_bits_width<31>();
    check_compile_time_bits_width<32>();

    check_compile_time_bits64_width<1>();
    check_compile_time_bits64_width<20>();
    check_compile_time_bits64_width<32>();
    check_compile_time_bits64_width<33>();
    check_compile_time_bits64_width<48>();
    check_compile_time_bits64_width<63>();
    check_compile_time_bits64_width<64>();
}

inline void test_compile_time_int_validation()
{
    // bits_required(0,5) is 3 bits, so a malicious packet can encode 6 or 7. reads must reject values above max.
    {
        uint8_t buffer[4 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 8 );
        uint32_t out_of_range = 7;
        writeStream.SerializeBits( out_of_range, 3 );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 4 );
        int32_t value = 0;
        serialize_check( ( serialize::SerializeIntConst<0, 5>( readStream, value ) == false ) );
    }

    // reads past the end of the buffer must fail cleanly
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::ReadStream readStream( buffer, 1 );
        int32_t value = 0;
        serialize_check( ( serialize::SerializeIntConst<0, 65535>( readStream, value ) == false ) );
    }
}

inline void test_compile_time_int64_validation()
{
    // a malicious packet can smuggle an out of range value into the bit headroom of the two dword path. reads must reject it.
    {
        uint8_t buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::WriteStream writeStream( buffer, 16 );
        const uint64_t out_of_range = ( 1ULL << 34 ) + 5;               // range [0, 2^34] is 35 bits, so values above 2^34 fit in the headroom
        uint32_t lo = uint32_t( out_of_range & 0xFFFFFFFF );
        uint32_t hi = uint32_t( out_of_range >> 32 );
        writeStream.SerializeBits( lo, 32 );
        writeStream.SerializeBits( hi, 3 );
        writeStream.Flush();

        serialize::ReadStream readStream( buffer, 16 );
        int64_t value = 0;
        serialize_check( ( serialize::SerializeInt64Const<0, ( int64_t(1) << 34 )>( readStream, value ) ) == false );
    }

    // reads past the end of the buffer must fail cleanly (the low dword fits, the high remainder does not)
    {
        uint8_t buffer[4 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::ReadStream readStream( buffer, 4 );
        int64_t value = 0;
        serialize_check( ( serialize::SerializeInt64Const<INT64_MIN, INT64_MAX>( readStream, value ) ) == false );
    }
}

inline void test_compile_time_bits_validation()
{
    // reads past the end of the buffer must fail cleanly
    {
        uint8_t buffer[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::ReadStream readStream( buffer, 1 );
        uint32_t value = 0;
        serialize_check( serialize::SerializeBitsConst<13>( readStream, value ) == false );
    }

    // the two dword path: the low dword fits, the high remainder does not
    {
        uint8_t buffer[4 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

        serialize::ReadStream readStream( buffer, 4 );
        uint64_t value = 0;
        serialize_check( serialize::SerializeBits64Const<48>( readStream, value ) == false );
    }

    // a direct read into an uninitialised destination, at 32 bits or fewer and above 32 bits
    {
        uint8_t buffer[16 + 8] = { 0 };         // + 8: read buffer allocations extend 8 bytes past the data
        {
            serialize::WriteStream writeStream( buffer, 16 );
            uint64_t narrow_in = 0xABCDEULL;
            uint64_t wide_in = 0x123456789ABCULL;
            serialize_check( serialize::SerializeBits64Const<20>( writeStream, narrow_in ) );
            serialize_check( serialize::SerializeBits64Const<48>( writeStream, wide_in ) );
            writeStream.Flush();
        }

        serialize::ReadStream readStream( buffer, 16 );
        uint64_t narrow;
        uint64_t wide;
        serialize_check( serialize::SerializeBits64Const<20>( readStream, narrow ) );
        serialize_check( serialize::SerializeBits64Const<48>( readStream, wide ) );
        serialize_check( narrow == 0xABCDEULL );
        serialize_check( wide == 0x123456789ABCULL );
    }

    // a read hands the stream zeroed groups: nothing is derived from the destination's prior contents
    {
        struct GroupProbeStream
        {
            enum { IsWriting = 0 };
            enum { IsReading = 1 };
            bool SerializeBits( uint32_t & group, int bits )
            {
                serialize_check( numGroups < 2 );
                seen[numGroups++] = group;
                group = 1;
                (void) bits;
                return true;
            }
            uint32_t seen[2] = { 0xFFFFFFFFU, 0xFFFFFFFFU };
            int numGroups = 0;
        };

        GroupProbeStream narrowStream;
        uint64_t narrow = 0xFFFFFFFFFFFFFFFFULL;
        serialize_check( serialize::SerializeBits64Const<20>( narrowStream, narrow ) );
        serialize_check( narrowStream.numGroups == 1 );
        serialize_check( narrowStream.seen[0] == 0 );
        serialize_check( narrow == 1 );

        GroupProbeStream wideStream;
        uint64_t wide = 0xFFFFFFFFFFFFFFFFULL;
        serialize_check( serialize::SerializeBits64Const<48>( wideStream, wide ) );
        serialize_check( wideStream.numGroups == 2 );
        serialize_check( wideStream.seen[0] == 0 );
        serialize_check( wideStream.seen[1] == 0 );
        serialize_check( wide == ( ( uint64_t(1) << 32 ) | 1 ) );
    }

    // a truncated multi-group read leaves an initialised destination unchanged
    {
        uint8_t buffer[4 + 8] = { 0 };

        serialize::ReadStream readStream( buffer, 4 );
        uint64_t value = 0xDEADBEEFCAFEF00DULL;
        serialize_check( serialize::SerializeBits64Const<48>( readStream, value ) == false );
        serialize_check( value == 0xDEADBEEFCAFEF00DULL );
    }
}

template <typename Stream, typename T> bool serialize_int_compile_time_dest( Stream & stream, T & value )
{
    serialize_int_compile_time( stream, value, 0, 1000 );
    return true;
}

template <typename Stream, typename T> bool serialize_int64_compile_time_dest( Stream & stream, T & value )
{
    serialize_int64_compile_time( stream, value, 0, 1000 );
    return true;
}

template <typename Stream, typename T> bool serialize_bits_compile_time_dest( Stream & stream, T & value )
{
    serialize_bits_compile_time( stream, value, 16 );
    return true;
}

template <typename Stream, typename T> bool serialize_bits64_compile_time_dest( Stream & stream, T & value )
{
    serialize_bits64_compile_time( stream, value, 40 );
    return true;
}

inline void test_compile_time_destination_fit()
{
    // the compile time forms refuse a value the destination cannot hold, as the runtime forms do, and leave it unchanged
    uint8_t buffer[16 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data
    {
        serialize::WriteStream writeStream( buffer, 16 );
        int32_t wide = 300;
        writeStream.SerializeInteger( wide, 0, 1000 );
        writeStream.Flush();
    }
    {
        serialize::ReadStream readStream( buffer, 16 );
        uint8_t value = 77;
        serialize_check( serialize_int_compile_time_dest( readStream, value ) == false );
        serialize_check( value == 77 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    {
        serialize::ReadStream readStream( buffer, 16 );
        uint8_t value = 77;
        serialize_check( serialize_int64_compile_time_dest( readStream, value ) == false );
        serialize_check( value == 77 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    {
        serialize::ReadStream readStream( buffer, 16 );
        uint8_t value = 77;
        serialize_check( serialize_bits_compile_time_dest( readStream, value ) == false );
        serialize_check( value == 77 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
    {
        serialize::WriteStream writeStream( buffer, 16 );
        uint64_t wide = uint64_t( 0x123456789ULL );
        serialize_check( serialize_bits64_compile_time_form<40>( writeStream, wide ) == true );
        writeStream.Flush();
    }
    {
        serialize::ReadStream readStream( buffer, 16 );
        uint32_t value = 77;
        serialize_check( serialize_bits64_compile_time_dest( readStream, value ) == false );
        serialize_check( value == 77 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }
}

// a packet exercising every compile time form next to its runtime twin, field for field

struct CompileTimeTestPacket
{
    CompileTimeTestPacket()
    {
        memset( (void*) this, 0, sizeof( CompileTimeTestPacket ) );
    }

    int32_t int_a;          // [-100,+100]
    int32_t int_b;          // [0,65535]
    int32_t int_c;          // [INT32_MIN,INT32_MAX]
    int64_t int64_small;    // [-100,+100]: single dword path
    int64_t int64_wide;     // [-5000000000,+5000000000]: two dword path
    int64_t int64_full;     // [INT64_MIN,INT64_MAX]
    uint32_t bits1;
    uint32_t bits7;
    uint32_t bits13;
    uint32_t bits23;
    uint32_t bits32;
    uint64_t bits48;        // the >32 bit serialize_bits case
    uint64_t bits64;
    bool flag_a;
    bool flag_b;

    void InitTypical()
    {
        int_a = -37;
        int_b = 12345;
        int_c = -123456789;
        int64_small = 55;
        int64_wide = 4123456789LL;
        int64_full = -123456789012345LL;
        bits1 = 1;
        bits7 = 97;
        bits13 = 5000;
        bits23 = 1234567;
        bits32 = 0xDEADBEEF;
        bits48 = 0x123456789ABCULL;
        bits64 = 0x123456789ABCDEF0ULL;
        flag_a = true;
        flag_b = false;
    }

    void InitLow()          // every field at its minimum legal value
    {
        int_a = -100;
        int_b = 0;
        int_c = INT32_MIN;
        int64_small = -100;
        int64_wide = -5000000000LL;
        int64_full = INT64_MIN;
        bits1 = 0;
        bits7 = 0;
        bits13 = 0;
        bits23 = 0;
        bits32 = 0;
        bits48 = 0;
        bits64 = 0;
        flag_a = false;
        flag_b = false;
    }

    void InitHigh()         // every field at its maximum legal value
    {
        int_a = +100;
        int_b = 65535;
        int_c = INT32_MAX;
        int64_small = +100;
        int64_wide = +5000000000LL;
        int64_full = INT64_MAX;
        bits1 = 1;
        bits7 = 127;
        bits13 = 8191;
        bits23 = 8388607;
        bits32 = 0xFFFFFFFF;
        bits48 = ( 1ULL << 48 ) - 1;
        bits64 = 0xFFFFFFFFFFFFFFFFULL;
        flag_a = true;
        flag_b = true;
    }

    template <typename Stream> bool SerializeRuntime( Stream & stream )
    {
        serialize_int( stream, int_a, -100, +100 );
        serialize_int( stream, int_b, 0, 65535 );
        serialize_int( stream, int_c, INT32_MIN, INT32_MAX );
        serialize_int64( stream, int64_small, -100, +100 );
        serialize_int64( stream, int64_wide, -5000000000LL, +5000000000LL );
        serialize_int64( stream, int64_full, INT64_MIN, INT64_MAX );
        serialize_bits( stream, bits1, 1 );
        serialize_bits( stream, bits7, 7 );
        serialize_bits( stream, bits13, 13 );
        serialize_bits( stream, bits23, 23 );
        serialize_bits( stream, bits32, 32 );
        serialize_bits( stream, bits48, 48 );
        serialize_bits( stream, bits64, 64 );
        serialize_bool( stream, flag_a );
        serialize_bool( stream, flag_b );
        return true;
    }

    template <typename Stream> bool SerializeCompileTime( Stream & stream )
    {
        serialize_int_compile_time( stream, int_a, -100, +100 );
        serialize_int_compile_time( stream, int_b, 0, 65535 );
        serialize_int_compile_time( stream, int_c, INT32_MIN, INT32_MAX );
        serialize_int64_compile_time( stream, int64_small, -100, +100 );
        serialize_int64_compile_time( stream, int64_wide, -5000000000LL, +5000000000LL );
        serialize_int64_compile_time( stream, int64_full, INT64_MIN, INT64_MAX );
        serialize_bits_compile_time( stream, bits1, 1 );
        serialize_bits_compile_time( stream, bits7, 7 );
        serialize_bits_compile_time( stream, bits13, 13 );
        serialize_bits_compile_time( stream, bits23, 23 );
        serialize_bits_compile_time( stream, bits32, 32 );
        serialize_bits64_compile_time( stream, bits48, 48 );
        serialize_bits64_compile_time( stream, bits64, 64 );
        serialize_bool_compile_time( stream, flag_a );
        serialize_bool_compile_time( stream, flag_b );
        return true;
    }

    bool operator == ( const CompileTimeTestPacket & other ) const
    {
        return int_a == other.int_a &&
               int_b == other.int_b &&
               int_c == other.int_c &&
               int64_small == other.int64_small &&
               int64_wide == other.int64_wide &&
               int64_full == other.int64_full &&
               bits1 == other.bits1 &&
               bits7 == other.bits7 &&
               bits13 == other.bits13 &&
               bits23 == other.bits23 &&
               bits32 == other.bits32 &&
               bits48 == other.bits48 &&
               bits64 == other.bits64 &&
               flag_a == other.flag_a &&
               flag_b == other.flag_b;
    }

    bool operator != ( const CompileTimeTestPacket & other ) const
    {
        return ! ( *this == other );
    }
};

inline void check_compile_time_packet( CompileTimeTestPacket & packet )
{
    const int BufferSize = 64;

    uint8_t buffer_runtime[BufferSize + 8];             // + 8: read buffer allocations extend 8 bytes past the data
    uint8_t buffer_compile_time[BufferSize + 8];        // + 8: read buffer allocations extend 8 bytes past the data
    memset( buffer_runtime, 0, sizeof( buffer_runtime ) );
    memset( buffer_compile_time, 0, sizeof( buffer_compile_time ) );

    serialize::WriteStream writeRuntime( buffer_runtime, BufferSize );
    serialize_check( packet.SerializeRuntime( writeRuntime ) == true );
    writeRuntime.Flush();

    serialize::WriteStream writeCompileTime( buffer_compile_time, BufferSize );
    serialize_check( packet.SerializeCompileTime( writeCompileTime ) == true );
    writeCompileTime.Flush();

    // the wire identity property: byte identical, so a code generator can switch forms without a wire change
    serialize_check( writeRuntime.GetBitsProcessed() == writeCompileTime.GetBitsProcessed() );
    serialize_check( memcmp( buffer_runtime, buffer_compile_time, BufferSize ) == 0 );

    // measure streams agree with the write streams (no aligns in this packet, so the measure is exact)
    serialize::MeasureStream measureRuntime;
    serialize_check( packet.SerializeRuntime( measureRuntime ) == true );
    serialize::MeasureStream measureCompileTime;
    serialize_check( packet.SerializeCompileTime( measureCompileTime ) == true );
    serialize_check( measureRuntime.GetBitsProcessed() == writeRuntime.GetBitsProcessed() );
    serialize_check( measureCompileTime.GetBitsProcessed() == writeCompileTime.GetBitsProcessed() );

    const int bytesWritten = (int) writeRuntime.GetBytesProcessed();

    // cross decode: runtime written bytes through the compile time form...
    {
        serialize::ReadStream readStream( buffer_runtime, bytesWritten );
        CompileTimeTestPacket read_packet;
        serialize_check( read_packet.SerializeCompileTime( readStream ) == true );
        serialize_check( read_packet == packet );
    }

    // ...and compile time written bytes through the runtime form
    {
        serialize::ReadStream readStream( buffer_compile_time, bytesWritten );
        CompileTimeTestPacket read_packet;
        serialize_check( read_packet.SerializeRuntime( readStream ) == true );
        serialize_check( read_packet == packet );
    }
}

inline void test_compile_time_packet()
{
    CompileTimeTestPacket packet;

    packet.InitTypical();
    check_compile_time_packet( packet );

    packet.InitLow();
    check_compile_time_packet( packet );

    packet.InitHigh();
    check_compile_time_packet( packet );
}

#endif // #if defined( SERIALIZE_HAS_COMPILE_TIME_SURFACE )

// Golden wire format test. The exact bytes produced by the serializer are pinned down here and must never change.
// If this test fails, the wire format has changed and previously written data no longer decodes: a breaking change.
// The values below are chosen so every platform quantizes identically (see the compressed float: 5.0 in [0,10]
// normalizes to exactly 0.5, so fp contraction differences between compilers cannot shift the quantized integer).

struct GoldenWireData
{
    uint32_t bits4;
    uint32_t bits11;
    uint32_t bits24;
    uint32_t bits32;
    int32_t int_small;
    int32_t int_full;
    bool flag;
#if !SERIALIZE_NO_FLOAT
    float float_value;
    float compressed_float_value;
    double double_value;
#else
    // Keep the same packet layout and golden bytes without interpreting these fields.
    uint32_t raw32;
    uint32_t code10;
    uint64_t raw64;
#endif // !SERIALIZE_NO_FLOAT
    uint8_t uint8_value;
    uint16_t uint16_value;
    uint32_t uint32_value;
    uint64_t uint64_value;
    int relative_near;
    int relative_far;
    uint8_t bytes[7];
    char string[16];
    char go_stones[8];
    int16_t fixed_q8_8;
    int32_t fixed_q16_16;
    int64_t fixed_q48_16;
    uint32_t fixed_q16_16_unsigned;
    serialize::int128_t fixed_q112_16_wide;
    serialize::int128_t fixed_q64_64_wide;
};

inline void GoldenWireInit( GoldenWireData & data )
{
    memset( (void*) &data, 0, sizeof( GoldenWireData ) );
    data.bits4 = 13;
    data.bits11 = 1445;
    data.bits24 = 11259375;
    data.bits32 = 0xDEADBEEF;
    data.int_small = -37;
    data.int_full = -123456789;
    data.flag = true;
#if !SERIALIZE_NO_FLOAT
    data.float_value = 3.1415926f;
    data.compressed_float_value = 5.0f;
    data.double_value = 1.0 / 3.0;
#else
    // Opaque bits 112..217 of golden_wire_bytes, in stream order.
    data.raw32 = 0x40490FDAu;
    data.code10 = 500;
    data.raw64 = 0x3FD5555555555555ULL;
#endif // !SERIALIZE_NO_FLOAT
    data.uint8_value = 0x7F;
    data.uint16_value = 0x1234;
    data.uint32_value = 0x12345678;
    data.uint64_value = 0x123456789ABCDEF0ULL;
    data.relative_near = 101;                   // difference of 1 from the base: exercises the one bit branch
    data.relative_far = 2100;                   // difference of 2000 from the base: exercises the twelve bit bucket
    const uint8_t golden_byte_data[7] = { 0xDE, 0xAD, 0xBE, 0xEF, 0xCA, 0xFE, 0x01 };
    memcpy( data.bytes, golden_byte_data, sizeof( golden_byte_data ) );
    serialize_copy_string( data.string, "golden", sizeof( data.string ) );
    // go stones, U+7881 U+77F3, as explicit UTF-8 bytes so the source file encoding can never change the golden bytes
    const char golden_go_stones[7] = { char(0xE7), char(0xA2), char(0x81), char(0xE7), char(0x9F), char(0xB3), 0 };
    serialize_copy_string( data.go_stones, golden_go_stones, sizeof( data.go_stones ) );
    data.fixed_q8_8 = int16_t( -( 3 * 256 + 64 ) );                                 // -3.25 in Q8.8
    data.fixed_q16_16 = 1234 * 65536 + 32768;                                       // 1234.5 in Q16.16
    data.fixed_q48_16 = -( int64_t( 54321 ) * 65536 + 12345 );                      // -54321.1883... in Q48.16
    data.fixed_q16_16_unsigned = 29999u * 65536 + 65535;                            // 29999.99998... in Q16.16: every fraction bit set
    data.fixed_q112_16_wide = serialize::int128_t( -( int64_t( 98765432109LL ) * 65536 + 4321 ) );      // -98765432109.066 in Q112.16: 75 bits on the wire, three groups
    data.fixed_q64_64_wide = ( serialize::int128_t( 0x0123456789ABCDEFLL ) << 64 )
                           + serialize::int128_t( 0x0FEDCBA987654321LL );           // Q64.64 over the full unit range: 128 bits, four groups, every group distinct
}

template <typename Stream> bool GoldenWireSerialize( Stream & stream, GoldenWireData & data )
{
    const int relative_base = 100;
    serialize_bits( stream, data.bits4, 4 );
    serialize_bits( stream, data.bits11, 11 );
    serialize_bits( stream, data.bits24, 24 );
    serialize_bits( stream, data.bits32, 32 );
    serialize_int( stream, data.int_small, -100, +100 );
    serialize_int( stream, data.int_full, INT32_MIN, INT32_MAX );
    serialize_bool( stream, data.flag );
#if !SERIALIZE_NO_FLOAT
    serialize_float( stream, data.float_value );
    serialize_compressed_float( stream, data.compressed_float_value, 0.0f, 10.0f, 0.01f );
    serialize_double( stream, data.double_value );
#else
    serialize_bits( stream, data.raw32, 32 );
    serialize_bits( stream, data.code10, 10 );
    serialize_bits( stream, data.raw64, 64 );
#endif // !SERIALIZE_NO_FLOAT
    serialize_uint8( stream, data.uint8_value );
    serialize_uint16( stream, data.uint16_value );
    serialize_uint32( stream, data.uint32_value );
    serialize_uint64( stream, data.uint64_value );
    serialize_int_relative( stream, relative_base, data.relative_near );
    serialize_int_relative( stream, relative_base, data.relative_far );
    serialize_align( stream );
    serialize_bytes( stream, data.bytes, (int) sizeof( data.bytes ) );
    serialize_string( stream, data.string, (int) sizeof( data.string ) );
    serialize_string( stream, data.go_stones, (int) sizeof( data.go_stones ) );
    serialize_align( stream );                  // the fixed point section starts byte aligned, so every byte pinned above it stays put
    serialize_fixed( stream, data.fixed_q8_8, 8, 8, -100, +100 );
    serialize_fixed( stream, data.fixed_q16_16, 16, 16, -2000, +2000 );
    serialize_fixed( stream, data.fixed_q48_16, 48, 16, -100000, +100000 );
    serialize_fixed( stream, data.fixed_q16_16_unsigned, 16, 16, 0, 30000 );
    serialize_align( stream );                  // the wide fixed section starts byte aligned, so every byte pinned above it stays put
    serialize_fixed( stream, data.fixed_q112_16_wide, 112, 16, -144115188075855872LL, +144115188075855872LL );      // ±2^57 units: 75 bits, the three group structure
    serialize_fixed( stream, data.fixed_q64_64_wide, 64, 64, INT64_MIN, INT64_MAX );                                // full unit range: 128 bits, the four group structure
    serialize_end( stream );                    // the message ends here, and so must the stream
    return true;
}

static const uint8_t golden_wire_bytes[] =
{
    0x5D, 0xDA, 0xF7, 0xE6, 0xD5, 0x77, 0xDF, 0x56, 0xEF, 0x9F, 0x75, 0x19,
    0x52, 0xBC, 0xDA, 0x0F, 0x49, 0x40, 0xF4, 0x55, 0x55, 0x55, 0x55, 0x55,
    0x55, 0x55, 0xFF, 0xFC, 0xD1, 0x48, 0xE0, 0x59, 0xD1, 0x48, 0xC0, 0x7B,
    0xF3, 0x6A, 0xE2, 0x59, 0xD1, 0x48, 0x84, 0xBA, 0x06, 0xDE, 0xAD, 0xBE,
    0xEF, 0xCA, 0xFE, 0x01, 0x06, 0x67, 0x6F, 0x6C, 0x64, 0x65, 0x6E, 0x06,
    0xE7, 0xA2, 0x81, 0xE7, 0x9F, 0xB3, 0xC0, 0x60, 0x00, 0x80, 0xA2, 0x7C,
    0xFC, 0xEC, 0x26, 0xCB, 0xFF, 0xFF, 0x4B, 0x1D, 0x1F, 0xEF, 0xD2, 0x1A,
    0x1F, 0x01, 0xE9, 0xFF, 0xFF, 0x09, 0x19, 0x2A, 0x3B, 0x4C, 0x5D, 0x6E,
    0x7F, 0x78, 0x6F, 0x5E, 0x4D, 0x3C, 0x2B, 0x1A, 0x09, 0x04
};

inline void test_golden_wire_format()
{
    // write side: serializing the golden values must produce exactly the golden bytes
    {
        uint8_t buffer[256];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        GoldenWireData data;
        GoldenWireInit( data );
        serialize_check( GoldenWireSerialize( stream, data ) == true );
        stream.Flush();
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( golden_wire_bytes ) );
        serialize_check( memcmp( buffer, golden_wire_bytes, sizeof( golden_wire_bytes ) ) == 0 );
    }

    // read side: the golden bytes must decode to the expected values, on every platform, forever
    {
        uint8_t buffer[256];
        memset( buffer, 0, sizeof( buffer ) );
        memcpy( buffer, golden_wire_bytes, sizeof( golden_wire_bytes ) );
        serialize::ReadStream stream( buffer, (int) sizeof( golden_wire_bytes ) );
        GoldenWireData data;
        memset( (void*) &data, 0, sizeof( GoldenWireData ) );
        serialize_check( GoldenWireSerialize( stream, data ) == true );

        GoldenWireData expected;
        GoldenWireInit( expected );
        serialize_check( data.bits4 == expected.bits4 );
        serialize_check( data.bits11 == expected.bits11 );
        serialize_check( data.bits24 == expected.bits24 );
        serialize_check( data.bits32 == expected.bits32 );
        serialize_check( data.int_small == expected.int_small );
        serialize_check( data.int_full == expected.int_full );
        serialize_check( data.flag == expected.flag );
#if !SERIALIZE_NO_FLOAT
        serialize_check( data.float_value == expected.float_value );
        serialize_check( fabs( data.compressed_float_value - expected.compressed_float_value ) <= 0.01f );
        serialize_check( data.double_value == expected.double_value );
#else
        serialize_check( data.raw32 == expected.raw32 );
        serialize_check( data.code10 == expected.code10 );
        serialize_check( data.raw64 == expected.raw64 );
#endif // !SERIALIZE_NO_FLOAT
        serialize_check( data.uint8_value == expected.uint8_value );
        serialize_check( data.uint16_value == expected.uint16_value );
        serialize_check( data.uint32_value == expected.uint32_value );
        serialize_check( data.uint64_value == expected.uint64_value );
        serialize_check( data.relative_near == expected.relative_near );
        serialize_check( data.relative_far == expected.relative_far );
        serialize_check( memcmp( data.bytes, expected.bytes, sizeof( data.bytes ) ) == 0 );
        serialize_check( strcmp( data.string, expected.string ) == 0 );
        serialize_check( strcmp( data.go_stones, expected.go_stones ) == 0 );
        serialize_check( data.fixed_q8_8 == expected.fixed_q8_8 );
        serialize_check( data.fixed_q16_16 == expected.fixed_q16_16 );
        serialize_check( data.fixed_q48_16 == expected.fixed_q48_16 );
        serialize_check( data.fixed_q16_16_unsigned == expected.fixed_q16_16_unsigned );
        serialize_check( data.fixed_q112_16_wide == expected.fixed_q112_16_wide );
        serialize_check( data.fixed_q64_64_wide == expected.fixed_q64_64_wide );
    }
}

inline void test_end_of_stream()
{
    // STANDARD.md, "end": the object ends at the bit index after its last field, and the stream
    // must end there too. Writers emit zero in the unused bits of the final byte; a reader's end
    // refuses non-zero unused bits (nonzero_padding) and any whole byte after the object
    // (trailing_data). Together they make the encoding canonical: one value, one byte sequence.

    // writer obligation: emit a message that ends 3 bits into its final byte, into a buffer
    // pre-filled with 0xFF so the zeros must come from the writer, not from the caller.
    uint8_t buffer[64];
    memset( buffer, 0xFF, sizeof( buffer ) );
    int bytesWritten = 0;
    {
        serialize::WriteStream writeStream( buffer, (int) sizeof( buffer ) );
        uint32_t head = 0xDEADBEEF;
        serialize_check( writeStream.SerializeBits( head, 32 ) == true );
        uint32_t tail = 5;
        serialize_check( writeStream.SerializeBits( tail, 3 ) == true );
        serialize_check( writeStream.SerializeEnd() == true );
        writeStream.Flush();
        bytesWritten = (int) writeStream.GetBytesProcessed();
        serialize_check( bytesWritten == 5 );
        serialize_check( writeStream.GetBitsProcessed() == 35 );                        // the end writes nothing
        serialize_check( ( buffer[bytesWritten-1] & 0xF8 ) == 0 );                      // writers must write zero
    }

    // the exact stream ends where the object does, and the end consumes the final byte's padding
    {
        serialize::ReadStream readStream( buffer, bytesWritten );
        uint32_t head = 0, tail = 0;
        serialize_check( readStream.SerializeBits( head, 32 ) && head == 0xDEADBEEF );
        serialize_check( readStream.SerializeBits( tail, 3 ) && tail == 5 );
        serialize_check( readStream.SerializeEnd() == true );
        serialize_check( readStream.GetBitsProcessed() == 40 );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_NONE );
    }

    // non-zero unused bits in the final byte: each one alone is refused, as nonzero_padding
    for ( int bit = 3; bit < 8; bit++ )
    {
        uint8_t doctored[64];
        memcpy( doctored, buffer, sizeof( doctored ) );
        doctored[bytesWritten-1] |= (uint8_t) ( 1 << bit );
        serialize::ReadStream readStream( doctored, bytesWritten );
        uint32_t head = 0, tail = 0;
        serialize_check( readStream.SerializeBits( head, 32 ) && head == 0xDEADBEEF );
        serialize_check( readStream.SerializeBits( tail, 3 ) && tail == 5 );        // the fields themselves never look
        serialize_check( readStream.SerializeEnd() == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_NONZERO_PADDING );
        uint32_t after = 0x1234;
        serialize_check( readStream.SerializeBits( after, 1 ) == false && after == 0x1234 );    // terminal
    }

    // one whole byte after the object, even a zero one, is trailing data
    {
        uint8_t padded[64];
        memcpy( padded, buffer, sizeof( padded ) );
        padded[bytesWritten] = 0;
        serialize::ReadStream readStream( padded, bytesWritten + 1 );
        uint32_t head = 0, tail = 0;
        serialize_check( readStream.SerializeBits( head, 32 ) && readStream.SerializeBits( tail, 3 ) );
        serialize_check( readStream.SerializeEnd() == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_TRAILING_DATA );
    }

    // an aligned object: zero unused bits, so the end is a zero bit check that still refuses a byte more
    {
        uint8_t aligned[16] = { 0xAB, 0x00 };
        serialize::ReadStream exact( aligned, 1 );
        uint32_t value = 0;
        serialize_check( exact.SerializeBits( value, 8 ) && value == 0xAB );
        serialize_check( exact.SerializeEnd() == true );
        serialize_check( exact.GetBitsProcessed() == 8 );
        serialize::ReadStream extra( aligned, 2 );
        serialize_check( extra.SerializeBits( value, 8 ) );
        serialize_check( extra.SerializeEnd() == false );
        serialize_check( extra.GetRefusal() == serialize::REFUSAL_TRAILING_DATA );
    }

    // the empty object: an empty stream ends at once, a stream of one zero byte does not
    {
        uint8_t empty[8] = { 0 };
        serialize::ReadStream exact( empty, 0 );
        serialize_check( exact.SerializeEnd() == true );
        serialize::ReadStream extra( empty, 1 );
        serialize_check( extra.SerializeEnd() == false );
        serialize_check( extra.GetRefusal() == serialize::REFUSAL_TRAILING_DATA );
    }

    // a failed stream refuses its end too, and keeps reporting the first reason
    {
        uint8_t data[16] = { 0x09 };
        serialize::ReadStream readStream( data, 1 );
        int32_t value = 0;
        serialize_check( readStream.SerializeInteger( value, 0, 8 ) == false );         // offset 9 of span 8
        serialize_check( readStream.SerializeEnd() == false );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }

    // the whole golden message: the pinned emission ends exactly, doctored copies do not
    {
        uint8_t golden[256];
        memset( golden, 0, sizeof( golden ) );
        memcpy( golden, golden_wire_bytes, sizeof( golden_wire_bytes ) );
        const int last = (int) sizeof( golden_wire_bytes ) - 1;
        serialize::ReadStream clean( golden, (int) sizeof( golden_wire_bytes ) );
        GoldenWireData data;
        memset( (void*) &data, 0, sizeof( GoldenWireData ) );
        serialize_check( GoldenWireSerialize( clean, data ) == true );

        golden[last] |= 0x80;                                                           // the golden ends unaligned: bit 7 is padding
        serialize::ReadStream doctored( golden, (int) sizeof( golden_wire_bytes ) );
        serialize_check( GoldenWireSerialize( doctored, data ) == false );
        serialize_check( doctored.GetRefusal() == serialize::REFUSAL_NONZERO_PADDING );
        golden[last] &= 0x7F;

        serialize::ReadStream longer( golden, (int) sizeof( golden_wire_bytes ) + 1 );
        serialize_check( GoldenWireSerialize( longer, data ) == false );
        serialize_check( longer.GetRefusal() == serialize::REFUSAL_TRAILING_DATA );
    }
}

inline void test_past_end_poison()
{
    // IMPLEMENTING.md, "The buffer contract": past-end memory is an implementation contract, not a format concern
    // (ruled 2026-08-15: the draft stands). The C++ reader loads 64-bit windows at byte
    // granularity and requires its caller to allocate at least 8 bytes past the data; bytes
    // past the end are loaded but never interpreted. This proves the "never interpreted"
    // half: poison planted beyond the stream end must not change a single decoded byte, and
    // must not change refusal behavior.

    // accept path: identical decode with a zeroed tail and a poisoned tail
    {
        uint8_t cleanBuffer[256];
        uint8_t poisonBuffer[256];
        memset( cleanBuffer, 0, sizeof( cleanBuffer ) );
        memset( poisonBuffer, 0xFF, sizeof( poisonBuffer ) );           // poison everywhere, including the loaded-but-never-interpreted window
        memcpy( cleanBuffer, golden_wire_bytes, sizeof( golden_wire_bytes ) );
        memcpy( poisonBuffer, golden_wire_bytes, sizeof( golden_wire_bytes ) );

        serialize::ReadStream cleanStream( cleanBuffer, (int) sizeof( golden_wire_bytes ) );
        GoldenWireData cleanData;
        memset( (void*) &cleanData, 0, sizeof( GoldenWireData ) );
        serialize_check( GoldenWireSerialize( cleanStream, cleanData ) == true );

        serialize::ReadStream poisonStream( poisonBuffer, (int) sizeof( golden_wire_bytes ) );
        GoldenWireData poisonData;
        memset( (void*) &poisonData, 0, sizeof( GoldenWireData ) );
        serialize_check( GoldenWireSerialize( poisonStream, poisonData ) == true );

        serialize_check( memcmp( &poisonData, &cleanData, sizeof( GoldenWireData ) ) == 0 );    // byte-identical decode
        serialize_check( poisonStream.GetBitsProcessed() == cleanStream.GetBitsProcessed() );
    }

    // refusal path: truncate the stream one byte short so the decode must fail. the bytes at
    // and past the truncated end are exactly where the reader's 64-bit window loads from, and
    // the refusal must be identical whether they are zero or poison.
    {
        const int truncatedBytes = (int) sizeof( golden_wire_bytes ) - 1;

        uint8_t cleanBuffer[256];
        uint8_t poisonBuffer[256];
        memset( cleanBuffer, 0, sizeof( cleanBuffer ) );
        memset( poisonBuffer, 0xFF, sizeof( poisonBuffer ) );
        memcpy( cleanBuffer, golden_wire_bytes, truncatedBytes );
        memcpy( poisonBuffer, golden_wire_bytes, truncatedBytes );

        serialize::ReadStream cleanStream( cleanBuffer, truncatedBytes );
        GoldenWireData cleanData;
        memset( (void*) &cleanData, 0, sizeof( GoldenWireData ) );
        serialize_check( GoldenWireSerialize( cleanStream, cleanData ) == false );

        serialize::ReadStream poisonStream( poisonBuffer, truncatedBytes );
        GoldenWireData poisonData;
        memset( (void*) &poisonData, 0, sizeof( GoldenWireData ) );
        serialize_check( GoldenWireSerialize( poisonStream, poisonData ) == false );

        serialize_check( poisonStream.GetBitsProcessed() == cleanStream.GetBitsProcessed() );   // both latched by the refusal, so both report the same position
        serialize_check( memcmp( &poisonData, &cleanData, sizeof( GoldenWireData ) ) == 0 );    // with identical partial state
    }
}


#if !SERIALIZE_NO_FLOAT
// ---------------------------------------------------------------------------------------
// Does THIS build actually fuse, and does it fuse ACROSS statements?
//
// The compressed float's whole FMA discipline is a pair of stores through float locals that
// keep the quantization's two roundings distinct. Whether a build EXERCISES that discipline
// depends on two things the source cannot see: whether the target has an FMA instruction at
// all, and what the compiler's contraction setting is. -ffp-contract=on buys nothing on an
// x86-64 without FMA, and a build that prints a green log while fusing nothing has claimed a
// discipline it never ran. So measure it and say which.
//
// The three probes are deliberately different questions:
//
//   is_live               -- one contractible statement against the same arithmetic forced
//                            through a volatile store. If they ever differ, this target has
//                            an FMA and this build is permitted to use it.
//   crosses_statements    -- a PLAIN local store against the volatile one. The language
//                            rounds a float local, so only a compiler contracting ACROSS the
//                            statement boundary -- or a target that carries a float local
//                            wider than float32 (x87, FLT_EVAL_METHOD == 2) -- can make these
//                            two disagree. The contraction case is the -ffp-contract=fast
//                            behaviour (GCC's default at every -O level), and it is not a
//                            stricter `on`: it is a different mode, in which a plain float
//                            local suppresses nothing. The WIRE is safe in either build --
//                            the audited home pins both roundings with
//                            SERIALIZE_FLOAT_FORCE_ROUND, which no contraction mode fuses
//                            through and no evaluation width widens -- but the frozen
//                            pre-split oracle in the differential below is a verbatim copy
//                            of code that predates the barrier, so it fuses or widens,
//                            computes non-conformant values, and its comparisons stand down
//                            on such a build (the negative-control sentinels keep their teeth
//                            everywhere; see the differential).
//   barrier_holds         -- the audited home's shape, a store pinned by
//                            SERIALIZE_FLOAT_FORCE_ROUND, against the volatile reference.
//                            These must NEVER disagree: the barrier is what the wire's
//                            contraction invariance rests on, so a toolchain that fuses
//                            through it is refused by name before a single vector runs.
//
// crosses_statements has to be DETECTED rather than inferred from the flag, because GCC
// before 14 mapped -ffp-contract=on onto fast. On such a toolchain, asking for
// statement-local contraction silently gets cross-statement contraction instead, and the
// honest report says which mode is actually live -- not a bit pattern mismatch that reads
// like a port bug.
// ---------------------------------------------------------------------------------------

// The three spellings, each in its OWN function and each kept out of line. Out of line is
// deliberate: written as three expressions in one loop they share the subexpression `a * b`,
// the optimizer merges it, and a multiply with more than one use is not one the backend will
// fuse -- so the probe could report "does not fuse" about a build that fuses perfectly well.
// noinline keeps the three arithmetics from being merged into one and makes the probe a
// question about the compiler's setting rather than about its common-subexpression pass.
//
// One honest limit, measured rather than assumed: at -O0 no contraction setting produces an
// FMA at all, so an unoptimized build reports "not available" -- which is exactly true of
// that binary, and is why the report is printed rather than asserted.

#if defined( _MSC_VER )
#define SERIALIZE_TEST_NOINLINE __declspec(noinline)
#elif defined( __GNUC__ ) || defined( __clang__ )
#define SERIALIZE_TEST_NOINLINE __attribute__((noinline))
#else
#define SERIALIZE_TEST_NOINLINE
#endif

// contractible: one expression, so any compiler permitted to contract at all may fuse it
SERIALIZE_TEST_NOINLINE inline float serialize_test_fp_one_expression( float a, float b, float c )
{
    return a * b + c;
}

// two statements through a plain float local. The language rounds a float local, so only a
// compiler contracting ACROSS the statement boundary can fuse this -- which is the shape of
// the compressed float's audited home, and the property under test.
SERIALIZE_TEST_NOINLINE inline float serialize_test_fp_two_statements( float a, float b, float c )
{
    const float product = a * b;
    return product + c;
}

// the reference: a volatile store forces the product to memory as float32, so no contraction
// setting on any compiler can fuse through it. This is what the other three are measured against.
SERIALIZE_TEST_NOINLINE inline float serialize_test_fp_forced_unfused( float a, float b, float c )
{
    volatile float product = a * b;
    return product + c;
}

// the audited home's shape: a local pinned by SERIALIZE_FLOAT_FORCE_ROUND. This is the
// mechanism the wire's contraction invariance rests on, probed directly.
SERIALIZE_TEST_NOINLINE inline float serialize_test_fp_two_statements_barriered( float a, float b, float c )
{
    float product = a * b;
    SERIALIZE_FLOAT_FORCE_ROUND( product );
    return product + c;
}

inline bool serialize_test_fp_contraction_is_live()
{
    for ( uint32_t code = 1; code < 20000; code++ )
    {
        const float norm = (float) code / 20000.0f;
        const float fused = serialize_test_fp_one_expression( norm, 200.0f, -100.0f );
        const float unfused = serialize_test_fp_forced_unfused( norm, 200.0f, -100.0f );
        uint32_t pattern_fused, pattern_unfused;
        memcpy( &pattern_fused, &fused, 4 );
        memcpy( &pattern_unfused, &unfused, 4 );
        if ( pattern_fused != pattern_unfused )
        {
            return true;
        }
    }
    return false;
}

inline bool serialize_test_fp_contraction_crosses_statements()
{
    for ( uint32_t code = 1; code < 20000; code++ )
    {
        const float norm = (float) code / 20000.0f;
        const float across = serialize_test_fp_two_statements( norm, 200.0f, -100.0f );
        const float unfused = serialize_test_fp_forced_unfused( norm, 200.0f, -100.0f );
        uint32_t pattern_across, pattern_unfused;
        memcpy( &pattern_across, &across, 4 );
        memcpy( &pattern_unfused, &unfused, 4 );
        if ( pattern_across != pattern_unfused )
        {
            return true;
        }
    }
    return false;
}

inline bool serialize_test_fp_barrier_holds()
{
    for ( uint32_t code = 1; code < 20000; code++ )
    {
        const float norm = (float) code / 20000.0f;
        const float barriered = serialize_test_fp_two_statements_barriered( norm, 200.0f, -100.0f );
        const float unfused = serialize_test_fp_forced_unfused( norm, 200.0f, -100.0f );
        uint32_t pattern_barriered, pattern_unfused;
        memcpy( &pattern_barriered, &barriered, 4 );
        memcpy( &pattern_unfused, &unfused, 4 );
        if ( pattern_barriered != pattern_unfused )
        {
            return false;
        }
    }
    return true;
}
#endif // !SERIALIZE_NO_FLOAT

// The -ffp-contract=on build exists to certify statement-local contraction. Where the
// compiler instead produces cross-statement contraction, that build cannot exercise the
// discipline it asked for, so it reports the return code CMakeLists.txt names in
// SKIP_RETURN_CODE and ctest records a skip. Every other build returns 0 and runs the suite.
inline int serialize_test_fp_contract_on_skip_return_code( bool crosses_statements )
{
#if defined( SERIALIZE_TEST_FP_CONTRACT_REQUESTED_ON )
    return crosses_statements ? 77 : 0;
#else
    (void) crosses_statements;
    return 0;
#endif
}

#if !SERIALIZE_NO_FLOAT
// The caption for this build, so the two runs CMake performs are telling apart in a CI log.
// CMakeLists.txt defines it on the -ffp-contract=on target; the default covers a hand build
// and says nothing it cannot know.

#if !defined( SERIALIZE_TEST_FP_CONTRACT )
#define SERIALIZE_TEST_FP_CONTRACT "the default flags"
#endif // #if !defined( SERIALIZE_TEST_FP_CONTRACT )

// Conformance vector for compressed_float over a range with a NON-ZERO min. Additive: the
// golden wire test above is untouched and its bytes are pinned forever.
//
// The golden's compressed_float is 5.0 over [0,10]: min is 0, so the reader's final add
// contributes nothing and a reader whose multiply and add are fused into one FMA decodes
// the identical float — that vector is structurally blind to reader contraction. This one
// pins the decoded BIT PATTERNS, not just the wire bytes, over [-100,100] at resolution
// 0.01 (max_integer_value = 20000, 15 bits per value), where the add is load-bearing:
//
//   written value   quantized   pinned decode   what a wrong reading produces
//   0.0             10000       0x00000000      nothing — on-quantum sanity row, agrees everywhere
//   -99.875         13          0xC2C7BD71      a writer widened to double quantizes 12, not 13:
//                                               the scaled product is exactly 12.5, a boundary
//                                               value landing between quanta, and double resolves
//                                               it to 12.499999... — different wire bytes
//   -33.34          6666        0xC2055C2A      a reader contracted to an FMA decodes 0xC2055C29
//
// The last row is why this test exists: at plain -O2 on arm64 (clang's default
// -ffp-contract=on), the pre-fix single-expression reader decoded 0xC2055C29 — one ulp off
// every conformant runtime, so an arm64 re-encode produced different wire — and no vector
// in the family could see it. Under -ffast-math (the gate binaries' former flags) the 0.0
// row also breaks: reciprocal approximation of the division decodes 0xB6298800.

template <typename Stream> bool CompressedFloatNonZeroMinSerialize( Stream & stream, float & a, float & b, float & c )
{
    serialize_compressed_float( stream, a, -100.0f, 100.0f, 0.01f );
    serialize_compressed_float( stream, b, -100.0f, 100.0f, 0.01f );
    serialize_compressed_float( stream, c, -100.0f, 100.0f, 0.01f );
    serialize_align( stream );
    return true;
}

inline void test_compressed_float_conformance_nonzero_min()
{
    static const uint8_t pinned_bytes[6] = { 0x10, 0xA7, 0x06, 0x80, 0x82, 0x06 };

    // write side: the strict two-rounding quantization must produce exactly these bytes
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        float a = 0.0f;
        float b = -99.875f;
        float c = -33.34f;
        serialize_check( CompressedFloatNonZeroMinSerialize( stream, a, b, c ) == true );
        stream.Flush();
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( pinned_bytes ) );
        serialize_check( memcmp( buffer, pinned_bytes, sizeof( pinned_bytes ) ) == 0 );
    }

    // read side: the decoded floats are pinned bit-exactly. tolerance comparison would
    // defeat the purpose — the divergence this detects is a single ulp.
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        memcpy( buffer, pinned_bytes, sizeof( pinned_bytes ) );
        serialize::ReadStream stream( buffer, (int) sizeof( pinned_bytes ) );
        float a = -1.0f;
        float b = -1.0f;
        float c = -1.0f;
        serialize_check( CompressedFloatNonZeroMinSerialize( stream, a, b, c ) == true );
        uint32_t bits_a, bits_b, bits_c;
        memcpy( &bits_a, &a, 4 );
        memcpy( &bits_b, &b, 4 );
        memcpy( &bits_c, &c, 4 );
        // These stay pinned unconditionally on every build the library supports, under every
        // contraction mode including -ffp-contract=fast: the reader's two roundings are
        // pinned by SERIALIZE_FLOAT_FORCE_ROUND, which no contraction setting fuses through.
        // Before the barrier, a consumer building this header at gcc's arm64 defaults
        // reconstructed the last of these as 0xC2055C29 -- one ulp off every conformant
        // runtime -- and this check is the one that caught it (issue #95).
        serialize_check( bits_a == 0x00000000u );
        serialize_check( bits_b == 0xC2C7BD71u );
        serialize_check( bits_c == 0xC2055C2Au );
    }
}

// Conformance vector for the WRITER's fusion class. Additive: every earlier vector is
// untouched. The nonzero-min vector above discriminates READER fusion (its write rows do not
// move under a fused writer -- measured), so a deleted writer barrier was invisible to the
// whole family. This one pins wire BYTES a fused writer cannot produce.
//
// The discriminating band is [2^23, 2^24) step counts -- the same band the normative integer
// clamp lives in (STANDARD.md, schema#109) -- because that is where the float32 ulp of the
// scaled product reaches 1 and the product's rounding decides the integer directly. Over
// [0, 16777215] at resolution 1 (max_integer_value = 2^24 - 1, 24 bits per value), measured
// exhaustively over every float in range on arm64: a writer whose product and +0.5 are fused
// into one FMA moves the quantized integer on 4,194,304 inputs -- every even float in the
// top binade -- and the first of them is 2^23 itself:
//
//   written value   pinned code   what a fused writer produces
//   8388608.0       8388608       8388609 -- one code up, different wire bytes
//   11184811.0      11184812      on-quantum-adjacent sanity row, agrees everywhere
//   16777215.0      16777215      the top code: the normative clamp's witness row
//
// The decoded BIT PATTERNS are pinned too. min is 0, so this vector is structurally blind to
// reader fusion -- that is the nonzero-min vector's job; the two vectors together cover both
// sides. serialize_test() runs on every supported build, including -ffp-contract=fast, so
// this is the vector that goes red if the writer's barrier is ever deleted.

template <typename Stream> bool CompressedFloatWriterFusionSerialize( Stream & stream, float & a, float & b, float & c )
{
    serialize_compressed_float( stream, a, 0.0f, 16777215.0f, 1.0f );
    serialize_compressed_float( stream, b, 0.0f, 16777215.0f, 1.0f );
    serialize_compressed_float( stream, c, 0.0f, 16777215.0f, 1.0f );
    serialize_align( stream );
    return true;
}

inline void test_compressed_float_conformance_writer_fusion()
{
    static const uint8_t pinned_bytes[9] = { 0x00, 0x00, 0x80, 0xAC, 0xAA, 0xAA, 0xFF, 0xFF, 0xFF };

    // write side: the strict two-rounding quantization must produce exactly these bytes.
    // 8388608.0f is the row a fused writer moves; the pinned bytes are unreachable from a
    // build whose writer rounds once.
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        float a = 8388608.0f;
        float b = 11184811.0f;
        float c = 16777215.0f;
        serialize_check( CompressedFloatWriterFusionSerialize( stream, a, b, c ) == true );
        stream.Flush();
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( pinned_bytes ) );
        serialize_check( memcmp( buffer, pinned_bytes, sizeof( pinned_bytes ) ) == 0 );
    }

    // read side: the decoded floats are pinned bit-exactly, same terms as every conformance
    // vector -- the divergences this family detects are single ulps, and tolerance would
    // hide them.
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        memcpy( buffer, pinned_bytes, sizeof( pinned_bytes ) );
        serialize::ReadStream stream( buffer, (int) sizeof( pinned_bytes ) );
        float a = -1.0f;
        float b = -1.0f;
        float c = -1.0f;
        serialize_check( CompressedFloatWriterFusionSerialize( stream, a, b, c ) == true );
        uint32_t bits_a, bits_b, bits_c;
        memcpy( &bits_a, &a, 4 );
        memcpy( &bits_b, &b, 4 );
        memcpy( &bits_c, &c, 4 );
        serialize_check( bits_a == 0x4B000000u );       // 8388608.0
        serialize_check( bits_b == 0x4B2AAAACu );       // 11184812.0
        serialize_check( bits_c == 0x4B7FFFFFu );       // 16777215.0
    }
}

// The non-zero-min conformance vector again, through the PRECOMPUTED entry point, with the
// constants a schema compiler derives for [-100,100] at resolution 0.01 written as literals —
// exactly what generated code would pass. Same pinned bytes, same pinned decoded bit patterns:
// the precomputed path is held to the conformance law directly, independently of the
// differential below.

template <typename Stream> bool CompressedFloatPrecomputedConformanceSerialize( Stream & stream, float & a, float & b, float & c )
{
    serialize_compressed_float_precomputed( stream, a, 20000, 15, 200.0f, -100.0f );
    serialize_compressed_float_precomputed( stream, b, 20000, 15, 200.0f, -100.0f );
    serialize_compressed_float_precomputed( stream, c, 20000, 15, 200.0f, -100.0f );
    serialize_align( stream );
    return true;
}

inline void test_compressed_float_precomputed_conformance()
{
    static const uint8_t pinned_bytes[6] = { 0x10, 0xA7, 0x06, 0x80, 0x82, 0x06 };

    // write side: the precomputed quantization must produce exactly the pinned bytes
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        float a = 0.0f;
        float b = -99.875f;
        float c = -33.34f;
        serialize_check( CompressedFloatPrecomputedConformanceSerialize( stream, a, b, c ) == true );
        stream.Flush();
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( pinned_bytes ) );
        serialize_check( memcmp( buffer, pinned_bytes, sizeof( pinned_bytes ) ) == 0 );
    }

    // read side: the decoded floats are pinned bit-exactly, as in the derive-per-call vector above
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        memcpy( buffer, pinned_bytes, sizeof( pinned_bytes ) );
        serialize::ReadStream stream( buffer, (int) sizeof( pinned_bytes ) );
        float a = -1.0f;
        float b = -1.0f;
        float c = -1.0f;
        serialize_check( CompressedFloatPrecomputedConformanceSerialize( stream, a, b, c ) == true );
        uint32_t bits_a, bits_b, bits_c;
        memcpy( &bits_a, &a, 4 );
        memcpy( &bits_b, &b, 4 );
        memcpy( &bits_c, &c, 4 );
        // pinned on the same terms as the derive-per-call vector above: see the note there
        serialize_check( bits_a == 0x00000000u );
        serialize_check( bits_b == 0xC2C7BD71u );
        serialize_check( bits_c == 0xC2055C2Au );
    }
}

// The mas-bandwidth/schema#82 differential: the derive-per-call compressed float against the
// precomputed one. Three implementations must be indistinguishable in measured bits, wire
// bytes, read acceptance and decoded BIT PATTERNS on every input:
//
//   reference   -- serialize_compressed_float_frozen_reference below, a verbatim copy of the
//                  serialize_compressed_float_internal body as it stood BEFORE it was split
//                  into serialize_compressed_float_params plus the precomputed home. FROZEN:
//                  never edit it. it is the code the audited home replaced, kept so the
//                  differential proves the split changed nothing, forever.
//   legacy      -- serialize_compressed_float( stream, value, min, max, res ), which since the
//                  split derives the constants per call and forwards to the audited home.
//   precomputed -- serialize_compressed_float_precomputed( ... ) with constants derived once
//                  per declaration by serialize_compressed_float_params, exactly as a schema
//                  compiler derives them at generation time.
//
// the declaration corpus is every compressed float declaration the schema compiler's examples,
// bench corpus and test data emit (harvested from the mas-bandwidth/schema PR #79 differential,
// which proved the same property for the Go generation-time fold), plus this repo's golden,
// conformance, fuzz and example declarations, plus shapes at the edges of the derivation
// itself: resolution coarser than the range, a step count that exactly fills its wire width,
// a million steps, and the clamp at the largest float below 2^32.
//
// inputs per declaration: a dense sweep with overshoot past both bounds, the quantization step
// edges and midpoints with their one-ulp neighbors (the midpoints are where a fused or widened
// writer diverges — STANDARD.md's 0.005-over-[0,10] class), specials (bounds and their one-ulp
// neighbors, negative zero, subnormals, float extremes), LCG uniform in-range values and LCG
// uniform float32 bit patterns — and on the read side every representable wire integer
// including the bit headroom, exhaustively up to 16-bit widths and sampled with the boundary
// codes pinned above that. decoded values compare by BIT PATTERN, never by tolerance: the
// divergence a fused or widened decode produces is one ulp, invisible to any tolerance.

template <typename Stream> bool serialize_compressed_float_frozen_reference( Stream & stream, float & value, float min, float max, float res )
{
    // verbatim pre-split serialize_compressed_float_internal, comments elided, statements
    // identical (locals included: the float stores are what pin the two roundings). DO NOT EDIT.
    serialize_assert( min < max && res > 0 );

    const float delta = max - min;

    float values = delta / res;

    serialize_assert( delta - delta == 0.0f );
    serialize_assert( values - values == 0.0f );

    if ( !( values >= 1.0f ) )
    {
        values = 1.0f;
    }
    else if ( values > 4294967040.0f )      // largest float below 2^32
    {
        values = 4294967040.0f;
    }

    const uint32_t maxIntegerValue = static_cast<uint32_t>( ceil(values) );

    const int bits = serialize::bits_required( 0, maxIntegerValue );

    uint32_t integerValue = 0;

    if ( Stream::IsWriting )
    {
        serialize_assert( value - value == 0.0f );

        float normalizedValue = (value - min) / delta;
        if ( !( normalizedValue >= 0.0f ) )
        {
            normalizedValue = 0.0f;
        }
        else if ( !( normalizedValue <= 1.0f ) )
        {
            normalizedValue = 1.0f;
        }
        const float scaled = normalizedValue * (float) maxIntegerValue;
        integerValue = static_cast<uint32_t>( floor( scaled + 0.5f ) );
        // STANDARD.md: the integer clamp is normative (2026-08-23) -- same
        // clamp as serialize_compressed_float above, same reason.
        if ( integerValue > maxIntegerValue )
        {
            integerValue = maxIntegerValue;
        }
    }

    if ( !stream.SerializeBits( integerValue, bits ) )
    {
        return false;
    }

    if ( Stream::IsReading )
    {
        if ( integerValue > maxIntegerValue )
        {
            return false;
        }
        const float normalizedValue = static_cast<float>( integerValue ) / float(maxIntegerValue);
        const float scaledValue = normalizedValue * delta;
        value = scaledValue + min;
    }

    return true;
}

// each helper drives the actual macro form under test, so the differential covers the macros as
// well as the internals (the compile time surface tests established this pattern)

template <typename Stream> bool serialize_compressed_float_legacy_form( Stream & stream, float & value, float min, float max, float res )
{
    serialize_compressed_float( stream, value, min, max, res );
    return true;
}

template <typename Stream> bool serialize_compressed_float_precomputed_form( Stream & stream, float & value, uint32_t max_integer_value, int bits, float delta, float min )
{
    serialize_compressed_float_precomputed( stream, value, max_integer_value, bits, delta, min );
    return true;
}

// ---------------------------------------------------------------------------------------
// THE NEGATIVE CONTROLS -- proof that this differential's eyes are open.
//
// Every check below compares implementations that are SUPPOSED to agree, and a test where
// everything agrees cannot distinguish "the split changed nothing" from "the comparison
// cannot see this class of change". The distinction is not hypothetical here: the whole FMA
// discipline in the audited home is a pair of stores through float locals, and whether
// DELETING them is visible depends entirely on the build. Measured on clang 21 / arm64 by
// folding the reader's two roundings back into one expression in
// serialize_compressed_float_precomputed_internal and rebuilding:
//
//     -ffp-contract=off    the falsified build PASSES  -- no teeth
//     -ffp-contract=on     the falsified build is RED  -- teeth
//     -ffp-contract=fast   the falsified build PASSES  -- no teeth
//
// The two "safe" settings are blind for opposite reasons: `off` forbids contraction in the
// frozen oracle too, so the fused spelling and the stored one compute the same thing;
// `fast` fuses ACROSS statements, so the frozen oracle fuses as well and the two forms stop
// being distinguishable. The mode that looks strictest has no teeth, and the mode this repo
// pins for the wire is the other one with no teeth. That is why CMakeLists.txt builds this
// suite a SECOND time at -ffp-contract=on: `off` is correct for the wire and toothless for
// this property, and the second build adds back the discrimination it costs.
//
// That covers the compiler. The two sentinels below cover the rest, and they do it on EVERY
// host and under EVERY flag: they are the same one-rounding perturbations spelled in
// DOUBLE, where no FMA hardware and no contraction setting is required to produce the
// divergence. Each runs alongside the real path over the whole corpus, and the differential
// FAILS if either ever stops diverging -- i.e. if a future edit ever leaves the wire bytes
// or the decoded bit patterns blind to a single-rounding quantization.
//
// This is the part that generalises, and it is the reason a control beats a contraction
// sweep: a sweep is something a person has to remember to run, and it proved this property
// exactly once. A control that fails when it stops diverging is permanent, and it does not
// depend on anyone choosing the right flag. It pays for itself immediately: at
// -ffp-contract=fast the read control drops to ZERO, because the compiler fuses the audited
// home into exactly the one-rounding sentinel -- so this suite now fails a `fast` build BY
// ITSELF, naming the reason, instead of passing green while blind.
//
// The sentinels are deliberately NOT compared against the frozen oracle for equality. They
// are supposed to disagree. That is the whole point. The divergence counts are printed, so
// the mass is visible and not just the verdict.
// ---------------------------------------------------------------------------------------

static uint64_t compressed_float_sentinel_write_divergences = 0;
static uint64_t compressed_float_sentinel_read_divergences = 0;

// Whether the frozen pre-split oracle computes conformant values in THIS build. The frozen
// reference is a verbatim copy of code that predates SERIALIZE_FLOAT_FORCE_ROUND, so under
// cross-statement contraction (-ffp-contract=fast, GCC's default) it fuses its two roundings
// into one, and under excess precision (x87, FLT_EVAL_METHOD == 2) it carries them wider than
// float32, while the barriered audited home does neither. On such a build its derived
// constants, wire bytes, acceptance and decoded patterns can all differ, so every comparison
// against it stands down; the sentinels above and the conformance vectors carry the teeth
// there. Set from the measured probe at the top of the differential -- detected, never
// inferred from flags.
static bool compressed_float_frozen_oracle_conformant = true;

// the writer's quantization with the two float roundings collapsed: the product and the
// +0.5 both taken in double, rounded once by the floor. the "widened to double"
// perturbation, permanently on watch.
inline uint32_t compressed_float_sentinel_write_code_one_rounding( float value, uint32_t max_integer_value, float delta, float min )
{
    float normalized = ( value - min ) / delta;
    if ( !( normalized >= 0.0f ) )
    {
        normalized = 0.0f;
    }
    else if ( !( normalized <= 1.0f ) )
    {
        normalized = 1.0f;
    }
    return (uint32_t) floor( (double) normalized * (double) max_integer_value + 0.5 );
}

// the reader's reconstruction with the multiply and the add collapsed into one rounding --
// exactly what an FMA contraction produces, spelled in double so it happens on hosts
// without an FMA instruction too.
inline float compressed_float_sentinel_read_value_one_rounding( uint32_t integer_value, uint32_t max_integer_value, float delta, float min )
{
    const float normalized = (float) integer_value / float(max_integer_value);
    return (float) ( (double) normalized * (double) delta + (double) min );
}

static uint64_t compressed_float_differential_check_count = 0;

#define serialize_differential_check( condition )                           \
    do                                                                      \
    {                                                                       \
        serialize_check( condition );                                       \
        compressed_float_differential_check_count++;                        \
    } while (0)

// one written value through all three implementations: measured bits, wire bytes and decoded
// bit patterns must agree exactly
inline void check_compressed_float_value_agrees( float value, float min, float max, float res, uint32_t max_integer_value, int bits, float delta )
{
    // measure: all three forms agree on cost
    serialize::MeasureStream measureReference;
    float measure_value = value;
    serialize_differential_check( serialize_compressed_float_frozen_reference( measureReference, measure_value, min, max, res ) == true );
    serialize::MeasureStream measureLegacy;
    measure_value = value;
    serialize_differential_check( serialize_compressed_float_legacy_form( measureLegacy, measure_value, min, max, res ) == true );
    serialize::MeasureStream measurePrecomputed;
    measure_value = value;
    serialize_differential_check( serialize_compressed_float_precomputed_form( measurePrecomputed, measure_value, max_integer_value, bits, delta, min ) == true );
    if ( compressed_float_frozen_oracle_conformant )
    {
        serialize_differential_check( measureReference.GetBitsProcessed() == measureLegacy.GetBitsProcessed() );
        serialize_differential_check( measureReference.GetBitsProcessed() == measurePrecomputed.GetBitsProcessed() );
    }

    // write: byte identical wire from all three
    uint8_t buffer_reference[8 + 8] = { 0 };            // + 8: read buffer allocations extend 8 bytes past the data
    uint8_t buffer_legacy[8 + 8] = { 0 };               // + 8: read buffer allocations extend 8 bytes past the data
    uint8_t buffer_precomputed[8 + 8] = { 0 };          // + 8: read buffer allocations extend 8 bytes past the data

    serialize::WriteStream writeReference( buffer_reference, 8 );
    float write_value = value;
    serialize_differential_check( serialize_compressed_float_frozen_reference( writeReference, write_value, min, max, res ) == true );
    writeReference.Flush();

    serialize::WriteStream writeLegacy( buffer_legacy, 8 );
    write_value = value;
    serialize_differential_check( serialize_compressed_float_legacy_form( writeLegacy, write_value, min, max, res ) == true );
    writeLegacy.Flush();

    serialize::WriteStream writePrecomputed( buffer_precomputed, 8 );
    write_value = value;
    serialize_differential_check( serialize_compressed_float_precomputed_form( writePrecomputed, write_value, max_integer_value, bits, delta, min ) == true );
    writePrecomputed.Flush();

    if ( compressed_float_frozen_oracle_conformant )
    {
        serialize_differential_check( writeReference.GetBitsProcessed() == writeLegacy.GetBitsProcessed() );
        serialize_differential_check( writeReference.GetBitsProcessed() == writePrecomputed.GetBitsProcessed() );
    }
    serialize_differential_check( memcmp( buffer_legacy, buffer_precomputed, 8 ) == 0 );
    if ( compressed_float_frozen_oracle_conformant )
    {
        serialize_differential_check( memcmp( buffer_reference, buffer_legacy, 8 ) == 0 );
        serialize_differential_check( memcmp( buffer_reference, buffer_precomputed, 8 ) == 0 );
    }

    // read: decoded BIT PATTERNS agree exactly — one ulp of divergence must fail
    serialize::ReadStream readReference( buffer_precomputed, 8 );
    float decoded_reference = 0.0f;
    serialize_differential_check( serialize_compressed_float_frozen_reference( readReference, decoded_reference, min, max, res ) == true );
    serialize::ReadStream readLegacy( buffer_precomputed, 8 );
    float decoded_legacy = 0.0f;
    serialize_differential_check( serialize_compressed_float_legacy_form( readLegacy, decoded_legacy, min, max, res ) == true );
    serialize::ReadStream readPrecomputed( buffer_precomputed, 8 );
    float decoded_precomputed = 0.0f;
    serialize_differential_check( serialize_compressed_float_precomputed_form( readPrecomputed, decoded_precomputed, max_integer_value, bits, delta, min ) == true );

    uint32_t pattern_reference, pattern_legacy, pattern_precomputed;
    memcpy( &pattern_reference, &decoded_reference, 4 );
    memcpy( &pattern_legacy, &decoded_legacy, 4 );
    memcpy( &pattern_precomputed, &decoded_precomputed, 4 );
    serialize_differential_check( pattern_legacy == pattern_precomputed );
    if ( compressed_float_frozen_oracle_conformant )
    {
        serialize_differential_check( pattern_reference == pattern_legacy );
        serialize_differential_check( pattern_reference == pattern_precomputed );
    }

    // the write-side negative control: the one-rounding quantization must still be able to
    // produce a DIFFERENT wire code than the audited home does, or the byte comparison above
    // has gone blind. The code is read back off the audited home's own wire rather than
    // recomputed, so the control is measured against the bytes the SHIPPED path actually
    // made — which keeps its teeth on every build, including one whose frozen oracle has
    // stood down.
    {
        serialize::ReadStream sentinelStream( buffer_precomputed, 8 );
        uint32_t wire_code = 0;
        if ( sentinelStream.SerializeBits( wire_code, bits ) )
        {
            if ( compressed_float_sentinel_write_code_one_rounding( value, max_integer_value, delta, min ) != wire_code )
            {
                compressed_float_sentinel_write_divergences++;
            }
        }
    }
}

// one wire integer through all three read paths: acceptance must agree (the headroom refusal),
// and accepted codes must decode to identical bit patterns
inline void check_compressed_float_code_agrees( uint32_t code, float min, float max, float res, uint32_t max_integer_value, int bits, float delta )
{
    uint8_t buffer[8 + 8] = { 0 };              // + 8: read buffer allocations extend 8 bytes past the data
    serialize::WriteStream writeStream( buffer, 8 );
    uint32_t raw = code;
    serialize_differential_check( writeStream.SerializeBits( raw, bits ) == true );
    writeStream.Flush();

    serialize::ReadStream readReference( buffer, 8 );
    float decoded_reference = 0.0f;
    const bool ok_reference = serialize_compressed_float_frozen_reference( readReference, decoded_reference, min, max, res );

    serialize::ReadStream readLegacy( buffer, 8 );
    float decoded_legacy = 0.0f;
    const bool ok_legacy = serialize_compressed_float_legacy_form( readLegacy, decoded_legacy, min, max, res );

    serialize::ReadStream readPrecomputed( buffer, 8 );
    float decoded_precomputed = 0.0f;
    const bool ok_precomputed = serialize_compressed_float_precomputed_form( readPrecomputed, decoded_precomputed, max_integer_value, bits, delta, min );

    if ( compressed_float_frozen_oracle_conformant )
    {
        serialize_differential_check( ok_reference == ok_legacy );
        serialize_differential_check( ok_reference == ok_precomputed );
        serialize_differential_check( ok_reference == ( code <= max_integer_value ) );  // the headroom refusal itself
    }
    serialize_differential_check( ok_legacy == ok_precomputed );
    serialize_differential_check( ok_legacy == ( code <= max_integer_value ) );         // the headroom refusal itself

    if ( ok_legacy )
    {
        uint32_t pattern_reference, pattern_legacy, pattern_precomputed;
        memcpy( &pattern_reference, &decoded_reference, 4 );
        memcpy( &pattern_legacy, &decoded_legacy, 4 );
        memcpy( &pattern_precomputed, &decoded_precomputed, 4 );
        serialize_differential_check( pattern_legacy == pattern_precomputed );
        if ( compressed_float_frozen_oracle_conformant )
        {
            serialize_differential_check( pattern_reference == pattern_legacy );
            serialize_differential_check( pattern_reference == pattern_precomputed );
        }

        // the read-side negative control: a one-rounding reconstruction must still be able
        // to land on a DIFFERENT bit pattern, or the pattern comparison above has gone
        // blind. The divergence is one ulp, which is exactly why this differential never
        // compares decoded values with a tolerance. Measured against the SHIPPED path's
        // decode, so it keeps its teeth on every build: if the audited home's two roundings
        // are ever fused -- a deleted barrier under -ffp-contract=fast is exactly this --
        // the home decodes what the sentinel decodes, the divergences drop to zero, and the
        // nonzero assertion below the corpus fails by name.
        const float sentinel_value = compressed_float_sentinel_read_value_one_rounding( code, max_integer_value, delta, min );
        uint32_t pattern_sentinel;
        memcpy( &pattern_sentinel, &sentinel_value, 4 );
        if ( pattern_sentinel != pattern_precomputed )
        {
            compressed_float_sentinel_read_divergences++;
        }
    }
}

struct CompressedFloatShape
{
    float min;
    float max;
    float res;
    uint32_t expected_max_integer_value;        // pinned: the constants a schema compiler emits for this declaration
    int expected_bits;                          // (the first eleven rows are the values the schema PR #79 differential published)
};

static const CompressedFloatShape compressed_float_shapes[] =
{
    // the schema compiler's corpus: examples, bench/corpus/RealWorld.schema and its test data
    { 0.0f,       2000.0f,        0.1f,       20000,       15 },
    { -2.0f,      2.0f,           0.25f,      16,          5  },
    { -90.0f,     90.0f,          0.5f,       360,         9  },
    { 0.0f,       30.0f,          0.5f,       60,          6  },
    { -100.0f,    100.0f,         0.25f,      800,         10 },
    { 0.0f,       2000.0f,        1.0f,       2000,        11 },
    { 0.0f,       10.0f,          0.02f,      500,         9  },
    { 0.0f,       100.0f,         0.01f,      10000,       14 },
    { -180.0f,    180.0f,         0.01f,      36000,       16 },
    { 0.0f,       10.0f,          0.01f,      1000,        10 },       // also this repo's golden wire declaration
    { -5.0f,      5.0f,           0.001f,     10000,       14 },
    // this repo's own declarations
    { -100.0f,    100.0f,         0.01f,      20000,       15 },       // the non-zero-min conformance vector
    { -10.0f,     10.0f,          0.01f,      2000,        11 },       // the fuzz harness declaration
    { -1.0f,      1.0f,           0.001f,     2000,        11 },       // example.cpp's orientation declaration
    // shapes at the edges of the derivation itself
    { 0.0f,       1.0f,           2.0f,       1,           1  },       // resolution coarser than the range: values clamps up to 1
    { 0.0f,       15.0f,          1.0f,       15,          4  },       // step count exactly fills the wire width: no headroom to refuse
    { 0.0f,       1000000.0f,     1.0f,       1000000,     20 },       // a million steps
    { 0.0f,       10000000000.0f, 1.0f,       4294967040u, 32 },       // values clamps down to the largest float below 2^32
    // shapes that discriminate the rounding rule itself: a fractional step count BELOW the half step,
    // where ceil and round disagree. Every row above lands on an integer or within half a step of one,
    // so all of them derive the same constants under either rule -- the corpus could not see a swap.
    { 0.0f,       10.0f,          0.3f,       34,          6  },       // 33.333332 steps: ceil 34, round 33 -- same width, different step count
    { 0.0f,       63.3f,          1.0f,       64,          7  },       // 63.3 steps: ceil 64 (7 bits), round 63 (6 bits) -- straddles a power of two, so the WIRE WIDTH moves
    // shapes in [2^23, 2^24), where the float32 ulp reaches 1 and the +0.5 rounding could
    // push the code past max_integer_value before the normative clamp (2026-08-23,
    // schema#109). The corpus was empty in this band, which is how the defect hid.
    { 0.0f,       8388609.0f,     1.0f,       8388609u,    24 },       // 2^23+1: the reader-rejects witness
    { 0.0f,       16777215.0f,    1.0f,       16777215u,   24 },       // 2^24-1: the wire-divergence witness
};

inline void test_compressed_float_top_of_range_clamp()
{
    // STANDARD.md's normative integer clamp (2026-08-23, schema#109; ruling: Glenn, live).
    // In [2^23, 2^24) the float32 ulp is 1, so scaled + 0.5f lands on a tie and
    // round-to-even can push the code past max_integer_value. Before the clamp,
    // witness A wrote a top-of-range code its own reader rejected, and witness B
    // wrote a code one bit wider than the field.
    {
        // witness A: [0, 8388609] at resolution 1 -> max_integer_value 2^23+1, 24 bits
        uint8_t buffer[16 + 8] = { 0 };
        serialize::WriteStream writeStream( buffer, 16 );
        float written = 8388609.0f;
        serialize_check( serialize::serialize_compressed_float_internal( writeStream, written, 0.0f, 8388609.0f, 1.0f ) == true );
        writeStream.Flush();
        serialize::ReadStream readStream( buffer, 16 );
        float value = 0.0f;
        serialize_check( serialize::serialize_compressed_float_internal( readStream, value, 0.0f, 8388609.0f, 1.0f ) == true );
        serialize_check( value == 8388609.0f );
    }
    {
        // witness B: [0, 16777215] at resolution 1 -> max_integer_value 2^24-1, 24 bits;
        // the unclamped code was 2^24, one bit wider than the field
        uint8_t buffer[16 + 8] = { 0 };
        serialize::WriteStream writeStream( buffer, 16 );
        float written = 16777215.0f;
        serialize_check( serialize::serialize_compressed_float_internal( writeStream, written, 0.0f, 16777215.0f, 1.0f ) == true );
        writeStream.Flush();
        serialize::ReadStream readStream( buffer, 16 );
        float value = 0.0f;
        serialize_check( serialize::serialize_compressed_float_internal( readStream, value, 0.0f, 16777215.0f, 1.0f ) == true );
        serialize_check( value == 16777215.0f );
    }
}

inline void test_compressed_float_precomputed_differential()
{
    // the frozen oracle predates the barrier: under cross-statement contraction it fuses,
    // so its comparisons stand down on such a build (see the declaration above)
    compressed_float_frozen_oracle_conformant = !serialize_test_fp_contraction_crosses_statements();

    const float float_max = 3.402823466e+38f;               // FLT_MAX, spelled so the header needs no float.h

    uint64_t lcg = 0xC0FFEE1234567890ULL;                   // fixed seed: failures reproduce

    #define serialize_differential_next_lcg() ( lcg = lcg * 6364136223846793005ULL + 1442695040888963407ULL )

    const int num_shapes = (int) ( sizeof( compressed_float_shapes ) / sizeof( compressed_float_shapes[0] ) );

    for ( int s = 0; s < num_shapes; s++ )
    {
        const float min = compressed_float_shapes[s].min;
        const float max = compressed_float_shapes[s].max;
        const float res = compressed_float_shapes[s].res;

        uint32_t max_integer_value = 0;
        int bits = 0;
        float delta = 0.0f;
        serialize::serialize_compressed_float_params( min, max, res, max_integer_value, bits, delta );

        // the derived constants are pinned against the schema compiler's generation-time table
        serialize_differential_check( max_integer_value == compressed_float_shapes[s].expected_max_integer_value );
        serialize_differential_check( bits == compressed_float_shapes[s].expected_bits );
        serialize_differential_check( delta == max - min );

        const double dmin = (double) min;
        const double ddelta = (double) delta;

        // dense sweep with overshoot a quarter of the range past both bounds
        {
            const int sweep_steps = 2048;
            const double lo = dmin - 0.25 * ddelta;
            const double span = 1.5 * ddelta;
            for ( int i = 0; i <= sweep_steps; i++ )
            {
                const float value = (float) ( lo + span * i / sweep_steps );
                check_compressed_float_value_agrees( value, min, max, res, max_integer_value, bits, delta );
            }
        }

        // quantization step edges and midpoints, with their one-ulp neighbors. the midpoints
        // are the discriminating band: 0.005 over [0,10] at 0.01 quantizes to 1 under the
        // required two roundings and to 0 under a fused or widened writer (STANDARD.md)
        {
            const uint32_t stride = max_integer_value / 512 + 1;
            for ( uint64_t k = 0; k <= max_integer_value; k += stride )      // 64 bit: k += stride must not wrap at the 2^32-clamped shape
            {
                const float on_quantum = (float) ( dmin + ddelta * ( (double) k / (double) max_integer_value ) );
                const float midpoint = (float) ( dmin + ddelta * ( ( (double) k + 0.5 ) / (double) max_integer_value ) );
                check_compressed_float_value_agrees( on_quantum, min, max, res, max_integer_value, bits, delta );
                check_compressed_float_value_agrees( nextafterf( on_quantum, -float_max ), min, max, res, max_integer_value, bits, delta );
                check_compressed_float_value_agrees( nextafterf( on_quantum, +float_max ), min, max, res, max_integer_value, bits, delta );
                check_compressed_float_value_agrees( midpoint, min, max, res, max_integer_value, bits, delta );
                check_compressed_float_value_agrees( nextafterf( midpoint, -float_max ), min, max, res, max_integer_value, bits, delta );
                check_compressed_float_value_agrees( nextafterf( midpoint, +float_max ), min, max, res, max_integer_value, bits, delta );
            }
        }

        // specials: the bounds and their one-ulp neighbors, both zeros, subnormals, extremes
        {
            const float specials[] =
            {
                min,
                max,
                nextafterf( min, -float_max ),
                nextafterf( min, +float_max ),
                nextafterf( max, -float_max ),
                nextafterf( max, +float_max ),
                min - res,
                max + res,
                min + res * 0.5f,
                max - res * 0.5f,
                min - delta,
                max + delta,
                0.0f,
                -0.0f,
                res,
                -res,
                float_max,
                -float_max,
                1.175494351e-38f,               // FLT_MIN
                -1.175494351e-38f,
                1.401298464e-45f,               // the smallest subnormal
                -1.401298464e-45f,
                1.0e30f,
                -1.0e30f,
            };
            for ( int i = 0; i < (int) ( sizeof( specials ) / sizeof( specials[0] ) ); i++ )
            {
                check_compressed_float_value_agrees( specials[i], min, max, res, max_integer_value, bits, delta );
            }
        }

#if defined( NDEBUG )
        // non-finite inputs are non-conforming and assert in debug (proven by the fork tests),
        // so the release build is where the differential can drive them: the clamp must force
        // NaN and both infinities to the same wire in all three implementations
        {
            const uint32_t non_finite_patterns[] = { 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7F800001u, 0xFFC00001u };
            for ( int i = 0; i < (int) ( sizeof( non_finite_patterns ) / sizeof( non_finite_patterns[0] ) ); i++ )
            {
                float value = 0.0f;
                memcpy( &value, &non_finite_patterns[i], 4 );
                check_compressed_float_value_agrees( value, min, max, res, max_integer_value, bits, delta );
            }
        }
#endif // #if defined( NDEBUG )

        // LCG uniform values across the range and its overshoot band
        {
            for ( int i = 0; i < 2048; i++ )
            {
                const double fraction = (double) ( serialize_differential_next_lcg() >> 11 ) * ( 1.0 / 9007199254740992.0 );     // [0,1) in 53 bits
                const float value = (float) ( dmin - 0.25 * ddelta + fraction * 1.5 * ddelta );
                check_compressed_float_value_agrees( value, min, max, res, max_integer_value, bits, delta );
            }
        }

        // LCG uniform float32 bit patterns, finite ones (non-finite writes assert in debug;
        // the release-only block above drives those deliberately)
        {
            for ( int i = 0; i < 2048; i++ )
            {
                const uint32_t pattern = (uint32_t) ( serialize_differential_next_lcg() >> 32 );
                float value = 0.0f;
                memcpy( &value, &pattern, 4 );
                if ( value - value == 0.0f )
                {
                    check_compressed_float_value_agrees( value, min, max, res, max_integer_value, bits, delta );
                }
            }
        }

        // the read side: every representable wire integer, including the bit headroom a
        // malicious packet can encode into. exhaustive up to 16-bit widths; above that the
        // boundary codes are pinned and the interior is sampled
        {
            const uint32_t top_code = ( bits == 32 ) ? 0xFFFFFFFFu : ( ( 1u << bits ) - 1u );
            if ( bits <= 16 )
            {
                for ( uint32_t code = 0; code <= top_code; code++ )
                {
                    check_compressed_float_code_agrees( code, min, max, res, max_integer_value, bits, delta );
                }
            }
            else
            {
                for ( uint32_t code = 0; code <= 1024; code++ )
                {
                    check_compressed_float_code_agrees( code, min, max, res, max_integer_value, bits, delta );
                }
                const uint32_t window_lo = max_integer_value - 512;                 // max_integer_value >= 2^16 here, so no underflow
                const uint32_t window_hi = ( top_code - max_integer_value < 512 ) ? top_code : max_integer_value + 512;
                for ( uint32_t code = window_lo; code <= window_hi && code >= window_lo; code++ )
                {
                    check_compressed_float_code_agrees( code, min, max, res, max_integer_value, bits, delta );
                }
                for ( uint32_t code = top_code - 64; code <= top_code && code >= top_code - 64; code++ )
                {
                    check_compressed_float_code_agrees( code, min, max, res, max_integer_value, bits, delta );
                }
                for ( int i = 0; i < 2048; i++ )
                {
                    const uint32_t code = ( (uint32_t) ( serialize_differential_next_lcg() >> 32 ) ) & top_code;
                    check_compressed_float_code_agrees( code, min, max, res, max_integer_value, bits, delta );
                }
            }
        }
    }

    #undef serialize_differential_next_lcg

    // the coverage floor: if the differential ever silently shrinks below the mass it was
    // built with, that is a test bug, and it fails here instead of fading quietly. A build
    // whose frozen oracle stood down runs fewer comparisons, so it is held to its own
    // measured floor rather than the full one.
    serialize_check( compressed_float_differential_check_count >= ( compressed_float_frozen_oracle_conformant ? 2000000 : 1600000 ) );

    if ( serialize_test_verbose() )
    {
        printf( "    (%llu checks, three implementations, %d declarations)\n",
                (unsigned long long) compressed_float_differential_check_count, num_shapes );
    }

    // the negative controls, CHECKED rather than merely reported: if a one-rounding writer
    // ever stops producing a different wire code, or a one-rounding reader ever stops
    // producing a different bit pattern, then everything above agrees for a reason that has
    // nothing to do with the split being correct, and this differential is decoration.
    serialize_check( compressed_float_sentinel_write_divergences > 0 );
    serialize_check( compressed_float_sentinel_read_divergences > 0 );

    if ( serialize_test_verbose() )
    {
        printf( "    (negative controls diverge on %llu wire codes and %llu decoded patterns -- both must be nonzero, or the comparison cannot see a single-rounding quantization)\n",
                (unsigned long long) compressed_float_sentinel_write_divergences,
                (unsigned long long) compressed_float_sentinel_read_divergences );
    }
}

#undef serialize_differential_check

// float and double carry FINITE values only, and every finite value bit exact (STANDARD.md,
// "Floating Point"). Both halves are pinned here.
//
// The kept half: -0 and the subnormals are finite, and a reader must hand back exactly the
// bits it was sent. These are the patterns a sanitizing implementation breaks (a sign of zero
// flipped, a subnormal flushed), so they are built by bit-cast, never by literal, and compared
// by bits, never by value: -0.0 == 0.0, so a value comparison proves nothing.
//
// The refused half: NaN with any payload or sign, signaling or quiet, and both infinities, are
// refused on read with non_finite_float, the destination untouched and the stream failed.

static const uint8_t golden_float_bytes[] =
{
    0x00, 0x00, 0x00, 0x80,                             // f32 0x80000000: -0.0
    0x01, 0x00, 0x00, 0x00,                             // f32 0x00000001: smallest subnormal
    0xFF, 0xFF, 0x7F, 0x80,                             // f32 0x807FFFFF: largest negative subnormal
    0xFF, 0xFF, 0x7F, 0x7F,                             // f32 0x7F7FFFFF: largest finite
    0x00, 0x00, 0x80, 0x00,                             // f32 0x00800000: smallest normal
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,     // f64 0x0000000000000001: smallest subnormal
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80      // f64 0x8000000000000000: -0.0
};

static const uint32_t golden_float_patterns[5] = { 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x7F7FFFFFu, 0x00800000u };
static const uint64_t golden_double_patterns[2] = { 0x0000000000000001ULL, 0x8000000000000000ULL };

static const uint32_t non_finite_float_patterns[] = { 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7F800001u, 0x7FC00001u, 0xFFFFFFFFu, 0x7FFFFFFFu, 0xFFC00000u, 0x7FDEAD00u };
static const uint64_t non_finite_double_patterns[] = { 0x7FF0000000000000ULL, 0xFFF0000000000000ULL, 0x7FF8000000000000ULL, 0x7FF0000000000001ULL, 0x7FF4000000000001ULL, 0xFFFFFFFFFFFFFFFFULL, 0x7FFFFFFFFFFFFFFFULL, 0xFFF8000000000000ULL };

template <typename Stream> bool GoldenFloatSerialize( Stream & stream, float * float_values, double * double_values )
{
    for ( int i = 0; i < 5; i++ )
    {
        serialize_float( stream, float_values[i] );
    }
    for ( int i = 0; i < 2; i++ )
    {
        serialize_double( stream, double_values[i] );
    }
    return true;
}

inline void test_float_finite_kept_bit_exact()
{
    // write side: the finite patterns above, bit-cast into float/double and serialized, must
    // produce exactly the pinned little-endian bytes: no flush, no sign change
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        float float_values[5];
        double double_values[2];
        for ( int i = 0; i < 5; i++ )
            memcpy( &float_values[i], &golden_float_patterns[i], 4 );
        for ( int i = 0; i < 2; i++ )
            memcpy( &double_values[i], &golden_double_patterns[i], 8 );
        serialize_check( GoldenFloatSerialize( stream, float_values, double_values ) == true );
        stream.Flush();
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( golden_float_bytes ) );
        serialize_check( memcmp( buffer, golden_float_bytes, sizeof( golden_float_bytes ) ) == 0 );
    }

    // read side: the recovered BIT PATTERNS must equal the transmitted ones exactly
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        memcpy( buffer, golden_float_bytes, sizeof( golden_float_bytes ) );
        serialize::ReadStream stream( buffer, (int) sizeof( golden_float_bytes ) );
        float float_values[5];
        double double_values[2];
        memset( float_values, 0, sizeof( float_values ) );
        memset( double_values, 0, sizeof( double_values ) );
        serialize_check( GoldenFloatSerialize( stream, float_values, double_values ) == true );
        for ( int i = 0; i < 5; i++ )
        {
            uint32_t bits = 0;
            memcpy( &bits, &float_values[i], 4 );
            serialize_check( bits == golden_float_patterns[i] );
        }
        for ( int i = 0; i < 2; i++ )
        {
            uint64_t bits = 0;
            memcpy( &bits, &double_values[i], 8 );
            serialize_check( bits == golden_double_patterns[i] );
        }
        serialize_check( stream.SerializeEnd() == true );
    }
}

inline void test_float_force_round_is_bit_exact()
{
    // SERIALIZE_FLOAT_FORCE_ROUND must preserve an already-rounded float32 value exactly on
    // every register class it selects, including the volatile fallback used on x86 without
    // SSE. Instantiating it here also covers that fallback at compile time.
    const uint32_t patterns[] = { 0x00000000u, 0x80000000u, 0x3F800000u, 0x4B7FFFFFu, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x00800000u, 0x80000001u };
    for ( int i = 0; i < (int) ( sizeof( patterns ) / sizeof( patterns[0] ) ); i++ )
    {
        float value = 0.0f;
        memcpy( &value, &patterns[i], 4 );
        SERIALIZE_FLOAT_FORCE_ROUND( value );
        uint32_t bits = 0;
        memcpy( &bits, &value, 4 );
        serialize_check( bits == patterns[i] );
    }

    // a product must round to float32 here exactly as it does through a volatile store
    volatile float a = 6666.0f / 20000.0f;
    volatile float b = 200.0f;
    float product = a * b;
    SERIALIZE_FLOAT_FORCE_ROUND( product );
    volatile float reference_slot = a * b;
    const float reference = reference_slot;
    uint32_t product_bits = 0;
    uint32_t reference_bits = 0;
    memcpy( &product_bits, &product, 4 );
    memcpy( &reference_bits, &reference, 4 );
    serialize_check( product_bits == reference_bits );
}

inline void test_compressed_float_intermediates_are_float32()
{
    // The compressed float derivation and quantization intermediates are pinned to float32
    // on every target. A build whose float arithmetic is carried wider than float32 (x87,
    // FLT_EVAL_METHOD == 2) must still emit the same wire code and the same decoded bits as
    // an SSE build. Both directions are pinned by BIT PATTERN, not tolerance: the divergence
    // is one ulp. [0,10] at resolution 0.01 is the declaration with a half-step at
    // 0x3ba3d709, the row where the widened and the float32-rounded sums land on different
    // sides of the round.

    const uint32_t input_bits = 0x3ba3d709u;       // just under the half step over [0,10]/0.01

    // writer: the normalized value, the product and the +0.5 sum are each rounded to float32,
    // so this input quantizes to code 1.
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        float value = 0.0f;
        memcpy( &value, &input_bits, 4 );
        serialize_check( serialize::serialize_compressed_float_internal( stream, value, 0.0f, 10.0f, 0.01f ) == true );
        stream.Flush();
        uint32_t code = 0;
        serialize::ReadStream raw( buffer, (int) sizeof( buffer ) );
        serialize_check( raw.SerializeBits( code, 10 ) == true );
        serialize_check( code == 1 );
    }

    // reader: wire code 1 decodes with the quotient, the product and the final add rounded to
    // float32, giving 0x3C23D70B rather than the widened 0x3C23D70A.
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        uint32_t code = 1;
        serialize_check( stream.SerializeBits( code, 10 ) == true );
        stream.Flush();
        float value = 0.0f;
        serialize::ReadStream read( buffer, (int) sizeof( buffer ) );
        serialize_check( serialize::serialize_compressed_float_internal( read, value, 0.0f, 10.0f, 0.01f ) == true );
        uint32_t bits = 0;
        memcpy( &bits, &value, 4 );
        serialize_check( bits == 0x3C23D70Bu );
    }
}

inline void test_float_non_finite_refused()
{
    // every non-finite float pattern, alone in its stream: refused with non_finite_float, the
    // destination untouched, and the stream terminal
    for ( int i = 0; i < (int) ( sizeof( non_finite_float_patterns ) / sizeof( non_finite_float_patterns[0] ) ); i++ )
    {
        uint8_t buffer[16];
        memset( buffer, 0, sizeof( buffer ) );
        const uint32_t pattern = serialize::host_to_network( non_finite_float_patterns[i] );
        memcpy( buffer, &pattern, 4 );
        buffer[4] = 0xFF;                                   // a further 8 bits a reader without the latch could read

        // REVERSED WITNESS: the bytes really are that pattern, readable as 32 raw bits. The
        // refusal below is the finite rule at work, not a short stream
        {
            serialize::ReadStream raw( buffer, 5 );
            uint32_t bits = 0;
            serialize_check( raw.SerializeBits( bits, 32 ) == true );
            serialize_check( bits == non_finite_float_patterns[i] );
        }

        serialize::ReadStream stream( buffer, 5 );
        float value = 1.5f;
        serialize_check( serialize::serialize_float_internal( stream, value ) == false );
        serialize_check( value == 1.5f );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_NON_FINITE_FLOAT );
        uint32_t after = 7;
        serialize_check( stream.SerializeBits( after, 8 ) == false );
        serialize_check( after == 7 );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_NON_FINITE_FLOAT );
    }

    for ( int i = 0; i < (int) ( sizeof( non_finite_double_patterns ) / sizeof( non_finite_double_patterns[0] ) ); i++ )
    {
        uint8_t buffer[24];
        memset( buffer, 0, sizeof( buffer ) );
        const uint64_t pattern = serialize::host_to_network( non_finite_double_patterns[i] );
        memcpy( buffer, &pattern, 8 );
        buffer[8] = 0xFF;

        // REVERSED WITNESS, as above
        {
            serialize::ReadStream raw( buffer, 9 );
            uint64_t bits = 0;
            uint32_t lo = 0, hi = 0;
            serialize_check( raw.SerializeBits( lo, 32 ) && raw.SerializeBits( hi, 32 ) );
            bits = ( uint64_t( hi ) << 32 ) | lo;
            serialize_check( bits == non_finite_double_patterns[i] );
        }

        serialize::ReadStream stream( buffer, 9 );
        double value = 2.25;
        serialize_check( serialize::serialize_double_internal( stream, value ) == false );
        serialize_check( value == 2.25 );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_NON_FINITE_FLOAT );
        uint32_t after = 7;
        serialize_check( stream.SerializeBits( after, 8 ) == false );
        serialize_check( after == 7 );
    }

    // the boundaries of the rule: the largest finite float and double pass, the next pattern up is infinity
    {
        serialize_check( serialize::float_bits_are_finite( 0x7F7FFFFFu ) );
        serialize_check( !serialize::float_bits_are_finite( 0x7F800000u ) );
        serialize_check( serialize::float_bits_are_finite( 0x80000000u ) );
        serialize_check( serialize::float_bits_are_finite( 0x807FFFFFu ) );
        serialize_check( serialize::double_bits_are_finite( 0x7FEFFFFFFFFFFFFFULL ) );
        serialize_check( !serialize::double_bits_are_finite( 0x7FF0000000000000ULL ) );
        serialize_check( serialize::double_bits_are_finite( 0x8000000000000000ULL ) );
    }

    // a non-finite value in the middle of a message fails the message
    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        memcpy( buffer, golden_float_bytes, sizeof( golden_float_bytes ) );
        const uint32_t nan = serialize::host_to_network( 0x7FC00000u );
        memcpy( buffer + 8, &nan, 4 );                      // the third float
        serialize::ReadStream stream( buffer, (int) sizeof( golden_float_bytes ) );
        float float_values[5];
        double double_values[2];
        memset( float_values, 0, sizeof( float_values ) );
        memset( double_values, 0, sizeof( double_values ) );
        serialize_check( GoldenFloatSerialize( stream, float_values, double_values ) == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_NON_FINITE_FLOAT );
        uint32_t untouched = 0;
        memcpy( &untouched, &float_values[2], 4 );
        serialize_check( untouched == 0 );
    }
}

inline void test_compressed_float_decode_is_finite()
{
    // STANDARD.md, "compressed_float": the decode must be finite. Every operand of the decode is
    // finite and the integer is in range, but the final add rounds, and at the top of a
    // declaration that reaches FLT_MAX it can round past it. The witness, worked by hand:
    // min = 3 * 2^103, max = FLT_MAX = 2^128 - 2^104, res = 2^104. delta = max - min is exactly
    // 2^128 - 5 * 2^103, halfway between two float32 values, and ties to even round it UP to
    // 2^128 - 2^105. Decoding max_integer_value gives normalized 1, scaled = delta, and
    // min + delta = 2^128 - 2^103: exactly halfway between FLT_MAX and 2^128, where ties to even
    // goes to 2^128, which is +inf.
    const float min = 3.0f * 10141204801825835211973625643008.0f;                   // 3 * 2^103
    const float max = 340282346638528859811704183484516925440.0f;                   // FLT_MAX
    const float res = 20282409603651670423947251286016.0f;                          // 2^104
    uint32_t max_integer_value = 0;
    int bits = 0;
    float delta = 0.0f;
    serialize::serialize_compressed_float_params( min, max, res, max_integer_value, bits, delta );

    // such a declaration is non-conforming, and a checked writer asserts on it (asserts.cpp proves
    // that), so the stream below carries the top integer as raw bits, and the read side rule is
    // what refuses it, in every build
    serialize_check( max_integer_value == 16777214 );
    serialize_check( bits == 24 );
    uint8_t buffer[16];
    memset( buffer, 0, sizeof( buffer ) );
    {
        serialize::WriteStream writeStream( buffer, 8 );
        uint32_t code = max_integer_value;
        serialize_check( writeStream.SerializeBits( code, bits ) );
        writeStream.Flush();
    }

    // REVERSED WITNESS: the decode arithmetic itself, without the finite rule, lands on +inf
    {
        const float normalizedValue = static_cast<float>( max_integer_value ) / float( max_integer_value );
        float scaledValue = normalizedValue * delta;
        SERIALIZE_FLOAT_FORCE_ROUND( scaledValue );
        const float decoded = scaledValue + min;
        uint32_t decoded_bits = 0;
        memcpy( &decoded_bits, &decoded, 4 );
        serialize_check( decoded_bits == 0x7F800000u );
    }

    // the reader refuses it, the destination untouched
    {
        serialize::ReadStream readStream( buffer, 8 );
        float value = 42.0f;
        serialize_check( serialize::serialize_compressed_float_precomputed_internal( readStream, value, max_integer_value, bits, delta, min ) == false );
        serialize_check( value == 42.0f );
        serialize_check( readStream.GetRefusal() == serialize::REFUSAL_NON_FINITE_FLOAT );
    }

    // one step below the top decodes finite and is accepted
    {
        uint8_t below[16];
        memset( below, 0, sizeof( below ) );
        serialize::WriteStream writeStream( below, 8 );
        uint32_t code = max_integer_value - 1;
        serialize_check( writeStream.SerializeBits( code, bits ) );
        writeStream.Flush();
        serialize::ReadStream readStream( below, 8 );
        float value = 0.0f;
        serialize_check( serialize::serialize_compressed_float_precomputed_internal( readStream, value, max_integer_value, bits, delta, min ) == true );
        uint32_t value_bits = 0;
        memcpy( &value_bits, &value, 4 );
        serialize_check( serialize::float_bits_are_finite( value_bits ) );
    }
}
#endif // !SERIALIZE_NO_FLOAT

// Conformance vectors for the zero-count and unaligned bytes paths (STANDARD.md, "bytes —
// count may be zero", ratified 2026-08-15 from the #56 re-audit). Additive pins. Each one
// discriminates: the wrong-but-plausible implementation produces DIFFERENT bytes, spelled
// out per vector, so a port carrying the divergence fails the pin instead of agreeing with
// itself forever — round-trip self-tests cannot catch a skipped align, because both halves
// skip the same one.

template <typename Stream> bool ZeroLengthBytesSerialize( Stream & stream, uint32_t & head, uint8_t * data, uint32_t & tail )
{
    serialize_bits( stream, head, 3 );
    serialize_bytes( stream, data, 0 );
    serialize_bits( stream, tail, 8 );
    return true;
}

inline void test_golden_zero_length_bytes()
{
    // { bits(5,3); bytes(count=0); bits(0xA5,8) }. The zero-length bytes still ALIGNS:
    // the pad lands in bits [3,8) and 0xA5 occupies byte 1. A port that early-returns on
    // count == 0 writes { 0x2D, 0x05 } — every later field shifted by five bits.
    static const uint8_t pinned_bytes[2] = { 0x05, 0xA5 };

    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        uint32_t head = 5;
        uint32_t tail = 0xA5;
        uint8_t data[1] = { 0 };
        serialize_check( ZeroLengthBytesSerialize( stream, head, data, tail ) == true );
        stream.Flush();
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( pinned_bytes ) );
        serialize_check( memcmp( buffer, pinned_bytes, sizeof( pinned_bytes ) ) == 0 );
    }

    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        memcpy( buffer, pinned_bytes, sizeof( pinned_bytes ) );
        serialize::ReadStream stream( buffer, (int) sizeof( pinned_bytes ) );
        uint32_t head = 0;
        uint32_t tail = 0;
        uint8_t data[1] = { 0 };
        serialize_check( ZeroLengthBytesSerialize( stream, head, data, tail ) == true );
        serialize_check( head == 5 );
        serialize_check( tail == 0xA5 );
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( pinned_bytes ) );
    }
}

template <typename Stream> bool ZeroLengthStringSerialize( Stream & stream, uint32_t & head, char * string, uint32_t & tail )
{
    serialize_bits( stream, head, 3 );
    serialize_string( stream, string, 8 );
    serialize_bits( stream, tail, 8 );
    return true;
}

#if ( defined( __cplusplus ) && __cplusplus >= 201103L ) || defined( _MSC_VER )
template <typename Stream> bool test_run_read_bytes_nullptr( Stream & stream )
{
    read_bytes( stream, nullptr, 0 );
    return true;
}
#endif

inline void test_zero_length_bytes_null_buffer()
{
    // A zero-length byte span may carry a null data pointer: an empty container is allowed to
    // return NULL from data(), and the operation must accept that. The zero-length bytes still
    // align, so the wire bytes match the non-null zero-length vector above.
    static const uint8_t pinned_bytes[2] = { 0x05, 0xA5 };

    uint8_t * null_data = NULL;

    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        uint32_t head = 5;
        uint32_t tail = 0xA5;
        serialize_check( ZeroLengthBytesSerialize( stream, head, null_data, tail ) == true );
        stream.Flush();
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( pinned_bytes ) );
        serialize_check( memcmp( buffer, pinned_bytes, sizeof( pinned_bytes ) ) == 0 );
    }

    {
        serialize::MeasureStream stream;
        uint32_t head = 5;
        uint32_t tail = 0xA5;
        serialize_check( ZeroLengthBytesSerialize( stream, head, null_data, tail ) == true );
    }

    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        memcpy( buffer, pinned_bytes, sizeof( pinned_bytes ) );
        serialize::ReadStream stream( buffer, (int) sizeof( pinned_bytes ) );
        uint32_t head = 0;
        uint32_t tail = 0;
        serialize_check( ZeroLengthBytesSerialize( stream, head, null_data, tail ) == true );
        serialize_check( head == 5 );
        serialize_check( tail == 0xA5 );
    }

    {
        // a null buffer with a positive length is caller misuse on read, and is refused
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::ReadStream stream( buffer, 8 );
        serialize_check( stream.SerializeBytes( null_data, 1 ) == false );
        serialize_check( stream.GetRefusal() == serialize::REFUSAL_VALUE_OUT_OF_RANGE );
    }

#if ( defined( __cplusplus ) && __cplusplus >= 201103L ) || defined( _MSC_VER )
    {
        // the split forms take the literal nullptr as well as a null pointer
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream writeStream( buffer, (int) sizeof( buffer ) );
        write_bytes( writeStream, nullptr, 0 );
        writeStream.Flush();
        serialize_check( writeStream.GetBitsProcessed() == 0 );
        serialize::ReadStream readStream( buffer, 8 );
        serialize_check( test_run_read_bytes_nullptr( readStream ) == true );
        serialize_check( readStream.GetBitsProcessed() == 0 );
    }
#endif
}

inline void test_golden_zero_length_string()
{
    // { bits(5,3); string("", buffer_size 8); bits(0xA5,8) }. The empty string is a 3-bit
    // length of 0, then the zero-length payload's align pads bits [6,8). A port whose
    // STRING path skips the empty-payload align writes { 0x45, 0x29 } — the exact hazard
    // the C port's comment names, and a separate code path from bytes in three ports.
    static const uint8_t pinned_bytes[2] = { 0x05, 0xA5 };

    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        uint32_t head = 5;
        uint32_t tail = 0xA5;
        char string[8] = { 0 };
        serialize_check( ZeroLengthStringSerialize( stream, head, string, tail ) == true );
        stream.Flush();
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( pinned_bytes ) );
        serialize_check( memcmp( buffer, pinned_bytes, sizeof( pinned_bytes ) ) == 0 );
    }

    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        memcpy( buffer, pinned_bytes, sizeof( pinned_bytes ) );
        serialize::ReadStream stream( buffer, (int) sizeof( pinned_bytes ) );
        uint32_t head = 0;
        uint32_t tail = 0;
        char string[8];
        memset( string, 0xFF, sizeof( string ) );
        serialize_check( ZeroLengthStringSerialize( stream, head, string, tail ) == true );
        serialize_check( head == 5 );
        serialize_check( string[0] == '\0' );
        serialize_check( tail == 0xA5 );
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( pinned_bytes ) );
    }
}

template <typename Stream> bool UnalignedBytesSerialize( Stream & stream, uint32_t & head, uint8_t * data, uint32_t & tail )
{
    serialize_bits( stream, head, 1 );
    serialize_bytes( stream, data, 2 );
    serialize_bits( stream, tail, 4 );
    return true;
}

inline void test_golden_unaligned_bytes()
{
    // { bits(1,1); bytes({0xEF,0xBE}, 2); bits(0x0F,4) }. Exercises serialize_bytes' OWN
    // align from bit index 1 — the case the golden vector structurally shadows, because an
    // explicit serialize_align immediately precedes its bytes field, making the operation's
    // internal align a no-op there.
    static const uint8_t pinned_bytes[4] = { 0x01, 0xEF, 0xBE, 0x0F };

    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream stream( buffer, (int) sizeof( buffer ) );
        uint32_t head = 1;
        uint32_t tail = 0x0F;
        uint8_t data[2] = { 0xEF, 0xBE };
        serialize_check( UnalignedBytesSerialize( stream, head, data, tail ) == true );
        stream.Flush();
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( pinned_bytes ) );
        serialize_check( memcmp( buffer, pinned_bytes, sizeof( pinned_bytes ) ) == 0 );
    }

    {
        uint8_t buffer[64];
        memset( buffer, 0, sizeof( buffer ) );
        memcpy( buffer, pinned_bytes, sizeof( pinned_bytes ) );
        serialize::ReadStream stream( buffer, (int) sizeof( pinned_bytes ) );
        uint32_t head = 0;
        uint32_t tail = 0;
        uint8_t data[2] = { 0, 0 };
        serialize_check( UnalignedBytesSerialize( stream, head, data, tail ) == true );
        serialize_check( head == 1 );
        serialize_check( data[0] == 0xEF );
        serialize_check( data[1] == 0xBE );
        serialize_check( tail == 0x0F );
        serialize_check( stream.GetBytesProcessed() == (int) sizeof( pinned_bytes ) );
    }
}

inline void test_measure_bound()
{
    // STANDARD.md, "The Measure Stream" (adopted 2026-08-15): a measure reports a size
    // sufficient at ANY starting bit position — a bound, not the packet size — and the
    // expected implementation charges worst-case 7 bits per alignment-performing
    // operation. Exact-from-zero accounting is non-conforming: it under-counts every
    // unaligned start.

    // the ruling's worked example: { bits(8); align; bits(8) }
    {
        serialize::MeasureStream measureStream;
        uint32_t byte_value = 0xAB;
        serialize_check( measureStream.SerializeBits( byte_value, 8 ) == true );
        serialize_check( measureStream.SerializeAlign() == true );
        serialize_check( measureStream.SerializeBits( byte_value, 8 ) == true );
        serialize_check( measureStream.GetBitsProcessed() == 23 );      // 8 + 7 + 8: the conservative charge.
                                                                        // an exact-from-zero measure reports 16 —
                                                                        // 2 bytes — which is NOT enough room when
                                                                        // the message lands at bit offset 1

        // written at every starting offset, the message's actual span never exceeds the
        // measure — the property the bound exists to guarantee
        for ( int offset = 0; offset < 8; offset++ )
        {
            uint8_t buffer[64];
            memset( buffer, 0, sizeof( buffer ) );
            serialize::WriteStream writeStream( buffer, (int) sizeof( buffer ) );
            for ( int i = 0; i < offset; i++ )
            {
                uint32_t one_bit = 1;
                serialize_check( writeStream.SerializeBits( one_bit, 1 ) == true );
            }
            const int64_t start = writeStream.GetBitsProcessed();
            serialize_check( writeStream.SerializeBits( byte_value, 8 ) == true );
            serialize_check( writeStream.SerializeAlign() == true );
            serialize_check( writeStream.SerializeBits( byte_value, 8 ) == true );
            const int64_t span = writeStream.GetBitsProcessed() - start;
            serialize_check( span <= measureStream.GetBitsProcessed() );
            if ( offset == 0 )
                serialize_check( span == 16 );                          // 2 bytes from an aligned start...
            if ( offset == 1 )
                serialize_check( span == 23 );                          // ...3 bytes of room needed from offset 1
        }
    }

    // measure >= written, across every message this suite pins. (The fuzz harness holds
    // the same inequality over arbitrary op programs on every run.)
    {
        GoldenWireData data;
        GoldenWireInit( data );
        serialize::MeasureStream measureStream;
        serialize_check( GoldenWireSerialize( measureStream, data ) == true );
        uint8_t buffer[256];
        memset( buffer, 0, sizeof( buffer ) );
        serialize::WriteStream writeStream( buffer, (int) sizeof( buffer ) );
        serialize_check( GoldenWireSerialize( writeStream, data ) == true );
        writeStream.Flush();
        serialize_check( measureStream.GetBitsProcessed() >= writeStream.GetBitsProcessed() );
    }

#if !SERIALIZE_NO_FLOAT
    {
        float float_values[5];
        double double_values[2];
        for ( int i = 0; i < 5; i++ )
            memcpy( &float_values[i], &golden_float_patterns[i], 4 );
        for ( int i = 0; i < 2; i++ )
            memcpy( &double_values[i], &golden_double_patterns[i], 8 );
        serialize::MeasureStream measureStream;
        serialize_check( GoldenFloatSerialize( measureStream, float_values, double_values ) == true );
        serialize_check( measureStream.GetBitsProcessed() >= 5 * 32 + 2 * 64 );     // no aligns: exact, and still a bound
    }
#endif // !SERIALIZE_NO_FLOAT

    {
        uint32_t head = 5;
        uint32_t tail = 0xA5;
        uint8_t data[1] = { 0 };
        serialize::MeasureStream measureStream;
        serialize_check( ZeroLengthBytesSerialize( measureStream, head, data, tail ) == true );
        serialize_check( measureStream.GetBitsProcessed() >= 16 );                  // 3 + pad + 8 written; measure charges 3 + 7 + 8
    }

    {
        uint32_t head = 5;
        uint32_t tail = 0xA5;
        char string[8] = { 0 };
        serialize::MeasureStream measureStream;
        serialize_check( ZeroLengthStringSerialize( measureStream, head, string, tail ) == true );
        serialize_check( measureStream.GetBitsProcessed() >= 16 );
    }

    {
        uint32_t head = 1;
        uint32_t tail = 0x0F;
        uint8_t data[2] = { 0xEF, 0xBE };
        serialize::MeasureStream measureStream;
        serialize_check( UnalignedBytesSerialize( measureStream, head, data, tail ) == true );
        serialize_check( measureStream.GetBitsProcessed() >= 28 );                  // 28 bits written; measure charges 1 + 7 + 16 + 4
    }
}

inline void test_unaligned_writer()
{
    // the bit writer stores each qword with memcpy, so the write buffer does not need any alignment.
    // exercise every byte offset within a qword, covering the WriteBits, WriteBytes and FlushBits store paths.

    uint32_t storage_words[( 256 + 8 ) / 4];                    // uint32_t backing guarantees 4 byte alignment without requiring C++11 alignas
    uint8_t * storage = (uint8_t*) storage_words;

    for ( int offset = 0; offset < 8; offset++ )
    {
        memset( storage, 0, sizeof( storage_words ) );

        uint8_t * buffer = storage + offset;

        uint8_t data[13];
        for ( int i = 0; i < (int) sizeof( data ); i++ )
            data[i] = (uint8_t) ( i * 47 + offset );

        serialize::WriteStream writeStream( buffer, 256 );
        writeStream.SerializeBits( 0x12345678, 32 );
        writeStream.SerializeBits( 123, 7 );
        writeStream.SerializeBytes( data, (int) sizeof( data ) );
        writeStream.SerializeBits( 0xDEADBEEF, 32 );
        writeStream.Flush();

        const int bytesWritten = (int) writeStream.GetBytesProcessed();

        serialize::ReadStream readStream( buffer, bytesWritten );
        uint32_t a = 0;
        serialize_check( readStream.SerializeBits( a, 32 ) == true );
        serialize_check( a == 0x12345678 );
        uint32_t b = 0;
        serialize_check( readStream.SerializeBits( b, 7 ) == true );
        serialize_check( b == 123 );
        uint8_t read_data[13];
        memset( read_data, 0, sizeof( read_data ) );
        serialize_check( readStream.SerializeBytes( read_data, (int) sizeof( read_data ) ) == true );
        serialize_check( memcmp( read_data, data, sizeof( data ) ) == 0 );
        uint32_t c = 0;
        serialize_check( readStream.SerializeBits( c, 32 ) == true );
        serialize_check( c == 0xDEADBEEF );
    }
}

inline void test_large_buffer()
{
    // bit counts are 64 bit, so buffers larger than the old 256 MB limit work. write a bulk
    // block that carries the stream past the 2^31 bit boundary (256 MB), then verify that
    // bitpacked values round trip on the far side of it.

    const int64_t bufferSize = int64_t( 320 ) * 1024 * 1024;
    uint8_t * buffer = (uint8_t*) malloc( (size_t) bufferSize + 8 );        // + 8: read buffer allocations extend 8 bytes past the data
    serialize_check( buffer != NULL );

    static uint8_t chunk[1024*1024];
    for ( int i = 0; i < (int) sizeof( chunk ); i++ )
        chunk[i] = (uint8_t) ( i * 37 );

    const int numChunks = 300;                                              // 300 MB of bulk data: past the 256 MB boundary

    int64_t bytesWritten = 0;
    {
        serialize::WriteStream writeStream( buffer, bufferSize );
        for ( int i = 0; i < numChunks; i++ )
            serialize_check( writeStream.SerializeBytes( chunk, sizeof( chunk ) ) == true );
        uint32_t sentinel = 0xDEADBEEF;
        serialize_check( writeStream.SerializeBits( sentinel, 32 ) == true );
        int32_t value = -12345;
        serialize_check( writeStream.SerializeInteger( value, -100000, +100000 ) == true );
        writeStream.Flush();
        bytesWritten = writeStream.GetBytesProcessed();
        serialize_check( writeStream.GetBitsProcessed() > int64_t( 1 ) << 31 );     // the bit count really did cross the old 32 bit boundary
    }

    {
        serialize::ReadStream readStream( buffer, bytesWritten );
        static uint8_t readChunk[1024*1024];
        for ( int i = 0; i < numChunks; i++ )
        {
            serialize_check( readStream.SerializeBytes( readChunk, sizeof( readChunk ) ) == true );
            serialize_check( memcmp( readChunk, chunk, sizeof( chunk ) ) == 0 );    // every chunk, including those before the boundary
        }
        uint32_t sentinel = 0;
        serialize_check( readStream.SerializeBits( sentinel, 32 ) == true );
        serialize_check( sentinel == 0xDEADBEEF );
        int32_t value = 0;
        serialize_check( readStream.SerializeInteger( value, -100000, +100000 ) == true );
        serialize_check( value == -12345 );
        serialize_check( readStream.GetBitsProcessed() > int64_t( 1 ) << 31 );
    }

    free( buffer );
}

#if defined( SERIALIZE_HAS_COMPILE_TIME_SURFACE )
template <typename Stream> bool serialize_int_compile_time_macro_local( Stream & stream, int32_t & int32_value )
{
    serialize_int_compile_time( stream, int32_value, -100, 100 );
    return true;
}

template <typename Stream> bool serialize_int64_compile_time_macro_local( Stream & stream, int64_t & int64_value )
{
    serialize_int64_compile_time( stream, int64_value, -5000000000LL, 5000000000LL );
    return true;
}

template <typename Stream> bool serialize_bits_compile_time_macro_local( Stream & stream, uint32_t & uint32_value )
{
    serialize_bits_compile_time( stream, uint32_value, 32 );
    return true;
}

template <typename Stream> bool serialize_bits64_compile_time_macro_local( Stream & stream, uint64_t & uint64_value )
{
    serialize_bits64_compile_time( stream, uint64_value, 64 );
    return true;
}

template <typename Stream> bool serialize_bool_compile_time_macro_local( Stream & stream, bool & uint32_bool_value )
{
    serialize_bool_compile_time( stream, uint32_bool_value );
    return true;
}
#endif // #if defined( SERIALIZE_HAS_COMPILE_TIME_SURFACE )

template <typename Stream> bool read_int_macro_local( Stream & stream, int32_t & int32_value )
{
    read_int( stream, int32_value, -100, 100 );
    return true;
}

template <typename Stream> bool write_int_macro_local( Stream & stream, int32_t & int32_value )
{
    write_int( stream, int32_value, -100, 100 );
    return true;
}

template <typename Stream> bool read_int64_macro_local( Stream & stream, int64_t & int64_value )
{
    read_int64( stream, int64_value, -5000000000LL, 5000000000LL );
    return true;
}

template <typename Stream> bool write_int64_macro_local( Stream & stream, int64_t & int64_value )
{
    write_int64( stream, int64_value, -5000000000LL, 5000000000LL );
    return true;
}

template <typename Stream> bool read_int128_macro_local( Stream & stream, serialize::int128_t & int128_value )
{
    read_int128( stream, int128_value, -1000000, 1000000 );
    return true;
}

template <typename Stream> bool write_int128_macro_local( Stream & stream, serialize::int128_t & int128_value )
{
    write_int128( stream, int128_value, -1000000, 1000000 );
    return true;
}

template <typename Stream> bool read_bits32_macro_local( Stream & stream, uint32_t & uint32_value )
{
    read_bits( stream, uint32_value, 32 );
    return true;
}

template <typename Stream> bool write_bits32_macro_local( Stream & stream, uint32_t & uint32_value )
{
    write_bits( stream, uint32_value, 32 );
    return true;
}

template <typename Stream> bool read_bits64_macro_local( Stream & stream, uint64_t & lo, uint64_t & hi )
{
    read_uint64( stream, lo );
    read_uint64( stream, hi );
    return true;
}

template <typename Stream> bool write_bits64_macro_local( Stream & stream, uint64_t & lo, uint64_t & hi )
{
    write_uint64( stream, lo );
    write_uint64( stream, hi );
    return true;
}

template <typename Stream> bool read_bits_value_macro_local( Stream & stream, uint64_t & uint64_value )
{
    read_bits( stream, uint64_value, 64 );
    return true;
}

template <typename Stream> bool write_bits_value_macro_local( Stream & stream, uint64_t & uint64_value )
{
    write_bits( stream, uint64_value, 64 );
    return true;
}

#if !SERIALIZE_NO_FLOAT
template <typename Stream> bool read_float_macro_local( Stream & stream, float & value )
{
    read_float( stream, value );
    return true;
}

template <typename Stream> bool write_float_macro_local( Stream & stream, float & float_value )
{
    write_float( stream, float_value );
    return true;
}

template <typename Stream> bool read_double_macro_local( Stream & stream, double & value )
{
    read_double( stream, value );
    return true;
}

template <typename Stream> bool write_double_macro_local( Stream & stream, double & double_value )
{
    write_double( stream, double_value );
    return true;
}
#endif // !SERIALIZE_NO_FLOAT

template <typename Stream> bool write_int_relative_macro_local( Stream & stream, int & previous, int & current_value )
{
    write_int_relative( stream, previous, current_value );
    return true;
}

template <typename Stream> bool read_int_relative_macro_local( Stream & stream, int & previous, int & current_value )
{
    read_int_relative( stream, previous, current_value );
    return true;
}

template <typename Stream> bool read_bytes_macro_local( Stream & stream, uint8_t * data_ptr )
{
    read_bytes( stream, data_ptr, 8 );
    return true;
}

template <typename Stream> bool write_bytes_macro_local( Stream & stream, uint8_t * data_ptr )
{
    write_bytes( stream, data_ptr, 8 );
    return true;
}

template <typename Stream> bool read_string_macro_local( Stream & stream, char * string_ptr, int buffer_size )
{
    read_string( stream, string_ptr, buffer_size );
    return true;
}

template <typename Stream> bool write_string_string_length_macro_local( Stream & stream, const char * string, size_t & string_length )
{
    write_string( stream, string, string_length );
    return true;
}

template <typename Stream> bool write_string_length_macro_local( Stream & stream, const char * string, int & length )
{
    write_string( stream, string, length );
    return true;
}

template <typename Stream> bool write_string_plain_macro_local( Stream & stream, const char * string, int buffer_size )
{
    write_string( stream, string, buffer_size );
    return true;
}

struct MacroLocalNamesPacket
{
    uint64_t lo;
    uint64_t hi;
    int32_t int32_value;
    int64_t int64_value;
    serialize::int128_t int128_value;
    uint32_t uint32_value;
    bool uint32_bool_value;
#if !SERIALIZE_NO_FLOAT
    float float_value;
    double double_value;
#endif // !SERIALIZE_NO_FLOAT

    template <typename Stream> bool Serialize( Stream & stream )
    {
        serialize_uint64( stream, lo );
        serialize_uint64( stream, hi );
        serialize_int( stream, int32_value, -100, 100 );
        serialize_int64( stream, int64_value, -5000000000LL, 5000000000LL );
        serialize_int128( stream, int128_value, -1000000, 1000000 );
        serialize_bits( stream, uint32_value, 32 );
        serialize_bool( stream, uint32_bool_value );
#if !SERIALIZE_NO_FLOAT
        serialize_float( stream, float_value );
        serialize_double( stream, double_value );
#endif // !SERIALIZE_NO_FLOAT
        return true;
    }
};

struct ForwardingReadStream
{
    static const bool IsReading = true;
    static const bool IsWriting = false;

    explicit ForwardingReadStream( serialize::ReadStream & inner ) : m_inner( inner ) {}

    bool SerializeInteger( int32_t & value, int32_t min, int32_t max )
    {
        return m_inner.SerializeInteger( value, min, max );
    }

    bool SerializeBytes( uint8_t * data, int64_t bytes )
    {
        return m_inner.SerializeBytes( data, bytes );
    }

    serialize::ReadStream & m_inner;
};

template <typename Stream> bool read_string_forwarding_stream( Stream & stream, char * string_ptr, int buffer_size )
{
    read_string( stream, string_ptr, buffer_size );
    return true;
}

inline void test_read_string_forwarding_stream()
{
    uint8_t buffer[64];
    const char * source = "forwarding stream";
    char string_ptr[32];

    serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
    serialize_check( write_string_plain_macro_local( write_stream, source, 32 ) == true );
    write_stream.Flush();

    memset( string_ptr, 0, sizeof( string_ptr ) );
    serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
    ForwardingReadStream forwarding_stream( read_stream );
    serialize_check( read_string_forwarding_stream( forwarding_stream, string_ptr, 32 ) == true );
    serialize_check( strcmp( string_ptr, source ) == 0 );
}

inline void test_macro_local_names()
{
    // The public macros expand at the caller, so their local variables must not collide with
    // identifiers the caller already uses. The names below are exactly those locals.
    uint8_t buffer[256];

    // the unified forms, whose locals are initialized before they are used
    {
        MacroLocalNamesPacket source;
        source.lo = 0x0123456789ABCDEFULL;
        source.hi = 0xFEDCBA9876543210ULL;
        source.int32_value = 37;
        source.int64_value = 5000000000LL;
        source.int128_value = serialize::int128_t( 123456 );
        source.uint32_value = 0xDEADBEEFu;
        source.uint32_bool_value = true;
#if !SERIALIZE_NO_FLOAT
        source.float_value = 1.25f;
        source.double_value = 1.0 / 3.0;
#endif // !SERIALIZE_NO_FLOAT

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( source.Serialize( write_stream ) == true );
        write_stream.Flush();

        MacroLocalNamesPacket target;
        target.lo = 1;
        target.hi = 2;
        target.int32_value = 3;
        target.int64_value = 4;
        target.int128_value = serialize::int128_t( 5 );
        target.uint32_value = 6;
        target.uint32_bool_value = false;
#if !SERIALIZE_NO_FLOAT
        target.float_value = 0.0f;
        target.double_value = 0.0;
#endif // !SERIALIZE_NO_FLOAT

        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( target.Serialize( read_stream ) == true );
        serialize_check( target.lo == source.lo );
        serialize_check( target.hi == source.hi );
        serialize_check( target.int32_value == source.int32_value );
        serialize_check( target.int64_value == source.int64_value );
        serialize_check( target.int128_value == source.int128_value );
        serialize_check( target.uint32_value == source.uint32_value );
        serialize_check( target.uint32_bool_value == source.uint32_bool_value );
#if !SERIALIZE_NO_FLOAT
        serialize_check( target.float_value == source.float_value );
        serialize_check( target.double_value == source.double_value );
#endif // !SERIALIZE_NO_FLOAT
    }

#if defined( SERIALIZE_HAS_COMPILE_TIME_SURFACE )
    {
        const int32_t int32_value_expected = 63;
        const int64_t int64_value_expected = 5000000000LL;
        const uint32_t uint32_value_expected = 0x0BADF00Du;
        const uint64_t uint64_value_expected = 0xCAFEBABEDEADBEEFULL;

        int32_t int32_value = int32_value_expected;
        int64_t int64_value = int64_value_expected;
        uint32_t uint32_value = uint32_value_expected;
        uint64_t uint64_value = uint64_value_expected;
        bool uint32_bool_value = true;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( serialize_int_compile_time_macro_local( write_stream, int32_value ) == true );
        serialize_check( serialize_int64_compile_time_macro_local( write_stream, int64_value ) == true );
        serialize_check( serialize_bits_compile_time_macro_local( write_stream, uint32_value ) == true );
        serialize_check( serialize_bits64_compile_time_macro_local( write_stream, uint64_value ) == true );
        serialize_check( serialize_bool_compile_time_macro_local( write_stream, uint32_bool_value ) == true );
        write_stream.Flush();

        int32_value = 0;
        int64_value = 0;
        uint32_value = 0;
        uint64_value = 0;
        uint32_bool_value = false;

        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( serialize_int_compile_time_macro_local( read_stream, int32_value ) == true );
        serialize_check( serialize_int64_compile_time_macro_local( read_stream, int64_value ) == true );
        serialize_check( serialize_bits_compile_time_macro_local( read_stream, uint32_value ) == true );
        serialize_check( serialize_bits64_compile_time_macro_local( read_stream, uint64_value ) == true );
        serialize_check( serialize_bool_compile_time_macro_local( read_stream, uint32_bool_value ) == true );
        serialize_check( int32_value == int32_value_expected );
        serialize_check( int64_value == int64_value_expected );
        serialize_check( uint32_value == uint32_value_expected );
        serialize_check( uint64_value == uint64_value_expected );
        serialize_check( uint32_bool_value == true );
    }
#endif // #if defined( SERIALIZE_HAS_COMPILE_TIME_SURFACE )

    // the separate read_ and write_ forms, whose locals name their destinations
    {
        const int32_t expected = -63;
        int32_t int32_value = expected;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_int_macro_local( write_stream, int32_value ) == true );
        write_stream.Flush();

        int32_value = 0;
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_int_macro_local( read_stream, int32_value ) == true );
        serialize_check( int32_value == expected );
    }

    {
        const int64_t expected = -4123456789LL;
        int64_t int64_value = expected;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_int64_macro_local( write_stream, int64_value ) == true );
        write_stream.Flush();

        int64_value = 0;
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_int64_macro_local( read_stream, int64_value ) == true );
        serialize_check( int64_value == expected );
    }

    {
        const serialize::int128_t expected = serialize::int128_t( -321 );
        serialize::int128_t int128_value = expected;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_int128_macro_local( write_stream, int128_value ) == true );
        write_stream.Flush();

        int128_value = 0;
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_int128_macro_local( read_stream, int128_value ) == true );
        serialize_check( int128_value == expected );
    }

    {
        const uint32_t expected = 0x12345678u;
        uint32_t uint32_value = expected;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_bits32_macro_local( write_stream, uint32_value ) == true );
        write_stream.Flush();

        uint32_value = 0;
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_bits32_macro_local( read_stream, uint32_value ) == true );
        serialize_check( uint32_value == expected );
    }

    {
        const uint64_t expected_lo = 0x1122334455667788ULL;
        const uint64_t expected_hi = 0x99AABBCCDDEEFF00ULL;
        uint64_t lo = expected_lo;
        uint64_t hi = expected_hi;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_bits64_macro_local( write_stream, lo, hi ) == true );
        write_stream.Flush();

        lo = 0;
        hi = 0;
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_bits64_macro_local( read_stream, lo, hi ) == true );
        serialize_check( lo == expected_lo );
        serialize_check( hi == expected_hi );
    }

    {
        const uint64_t expected = 0x0F1E2D3C4B5A6978ULL;
        uint64_t uint64_value = expected;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_bits_value_macro_local( write_stream, uint64_value ) == true );
        write_stream.Flush();

        uint64_value = 0;
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_bits_value_macro_local( read_stream, uint64_value ) == true );
        serialize_check( uint64_value == expected );
    }

#if !SERIALIZE_NO_FLOAT
    {
        const float expected = -3.5f;
        float float_value = expected;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_float_macro_local( write_stream, float_value ) == true );
        write_stream.Flush();

        float read_value = 0.0f;
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_float_macro_local( read_stream, read_value ) == true );
        serialize_check( read_value == expected );
    }

    {
        const double expected = -2.5;
        double double_value = expected;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_double_macro_local( write_stream, double_value ) == true );
        write_stream.Flush();

        double read_value = 0.0;
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_double_macro_local( read_stream, read_value ) == true );
        serialize_check( read_value == expected );
    }
#endif // !SERIALIZE_NO_FLOAT

    {
        const int expected = 100;
        int previous = 0;
        int current_value = expected;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_int_relative_macro_local( write_stream, previous, current_value ) == true );
        write_stream.Flush();

        previous = 0;
        current_value = 0;
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_int_relative_macro_local( read_stream, previous, current_value ) == true );
        serialize_check( current_value == expected );
    }

    {
        uint8_t whole[8] = { (uint8_t) 1, (uint8_t) 2, (uint8_t) 3, (uint8_t) 4, (uint8_t) 5, (uint8_t) 6, (uint8_t) 7, (uint8_t) 8 };
        uint8_t data_ptr[8];

        for ( int i = 0; i < 8; i++ )
        {
            data_ptr[i] = whole[i];
        }

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_bytes_macro_local( write_stream, data_ptr ) == true );
        write_stream.Flush();

        for ( int i = 0; i < 8; i++ )
        {
            data_ptr[i] = 0;
        }

        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_bytes_macro_local( read_stream, data_ptr ) == true );
        serialize_check( memcmp( data_ptr, whole, 8 ) == 0 );
    }

    {
        const char * expected = "macro names";
        char string_ptr[32];

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_string_plain_macro_local( write_stream, expected, 32 ) == true );
        write_stream.Flush();

        memset( string_ptr, 0, sizeof( string_ptr ) );
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_string_macro_local( read_stream, string_ptr, 32 ) == true );
        serialize_check( strcmp( string_ptr, expected ) == 0 );
    }

    {
        char text[32] = "macro names";
        size_t string_length = 32;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_string_string_length_macro_local( write_stream, text, string_length ) == true );
        write_stream.Flush();

        char read_text[32];
        memset( read_text, 0, sizeof( read_text ) );
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_string_macro_local( read_stream, read_text, 32 ) == true );
        serialize_check( strcmp( read_text, text ) == 0 );
    }

    {
        char text[32] = "macro names";
        int length = 32;

        serialize::WriteStream write_stream( buffer, (int64_t) sizeof( buffer ) );
        serialize_check( write_string_length_macro_local( write_stream, text, length ) == true );
        write_stream.Flush();

        char read_text[32];
        memset( read_text, 0, sizeof( read_text ) );
        serialize::ReadStream read_stream( buffer, write_stream.GetBytesProcessed() );
        serialize_check( read_string_macro_local( read_stream, read_text, 32 ) == true );
        serialize_check( strcmp( read_text, text ) == 0 );
    }
}

inline void test_fp_contract_on_skip_return_code()
{
#if defined( SERIALIZE_TEST_FP_CONTRACT_REQUESTED_ON )
    serialize_check( serialize_test_fp_contract_on_skip_return_code( false ) == 0 );
    serialize_check( serialize_test_fp_contract_on_skip_return_code( true ) == 77 );
#else
    serialize_check( serialize_test_fp_contract_on_skip_return_code( false ) == 0 );
    serialize_check( serialize_test_fp_contract_on_skip_return_code( true ) == 0 );
#endif
}

#define SERIALIZE_RUN_TEST( test_function )                                 \
    do                                                                      \
    {                                                                       \
        ::printf( #test_function "\n" );                                    \
        test_function();                                                    \
    }                                                                       \
    while (0)

inline void serialize_test()
{
#if !SERIALIZE_NO_FLOAT
    const bool fp_contraction_live = serialize_test_fp_contraction_is_live();
    const bool fp_contraction_crosses_statements = serialize_test_fp_contraction_crosses_statements();
    const int fp_contract_on_skip_return_code =
        serialize_test_fp_contract_on_skip_return_code( fp_contraction_crosses_statements );

    // This binary is CMake's second build of the suite, and it asked for STATEMENT-LOCAL
    // contraction. GCC before 14 mapped -ffp-contract=on onto =fast and gives cross-statement
    // contraction instead, which is a different and unsupported thing. That is a fact about
    // the toolchain, not a defect in the library, so this build stands down rather than
    // reporting a failure it did not find. The -ffp-contract=off build is still the gate on
    // such a compiler, and its negative controls still carry the discrimination there.
    // Anyone transplanting the -ffp-contract=on build to another repo should carry this check.
    if ( fp_contract_on_skip_return_code != 0 )
    {
        printf( "*** STANDING DOWN: asked for -ffp-contract=on and this compiler produced CROSS-STATEMENT contraction (GCC before 14 maps =on onto =fast), so the discriminating build is not available on this toolchain ***\n\n" );
        fflush( stdout );
        exit( fp_contract_on_skip_return_code );
    }

    // which build this is, and whether its contraction setting is buying anything on this
    // target. Reported under SERIALIZE_TEST_VERBOSE, never asserted: a host with no FMA
    // instruction cannot fuse however the flag is set, and that is a fact about the host,
    // not a failure. A green log must never claim a discipline it did not exercise — the
    // claim is on demand now, and the default log claims nothing beyond the names.
    if ( serialize_test_verbose() )
    {
        printf( "built with %s; fp contraction is %s in this build\n\n",
                SERIALIZE_TEST_FP_CONTRACT,
                !fp_contraction_live               ? "NOT AVAILABLE -- this target does not fuse, so the compressed float's rounding barriers are compiled but not exercised"
                : fp_contraction_crosses_statements ? "LIVE and CROSSING STATEMENTS, or excess precision -- the wire path is barriered against both; the frozen pre-split oracle computes non-conformant values in this build, so its comparisons stand down"
                                                    : "LIVE and statement-local -- the compressed float's rounding barriers are under test" );
    }

#if defined( __FAST_MATH__ )
    // -ffast-math is refused by name, before a single vector runs. Contraction is not the
    // problem there -- the barriers hold under fast-math too -- the unsafe transformations
    // are: reciprocal approximation of the reader's division decodes 0xB6298800 where every
    // conformant runtime decodes 0x00000000, and no barrier on the product can repair a
    // quotient that was never correctly rounded. A -ffast-math build cannot produce a
    // conformant wire, so the honest report is this one, not a bit pattern mismatch that
    // reads like a library bug.
    printf( "This build uses -ffast-math (or -Ofast), which licenses reciprocal approximation and\n"
            "reassociation in the exact arithmetic the compressed float conformance vectors pin.\n"
            "The wire cannot be conformant from this build. Rebuild without -ffast-math.\n\n" );
    serialize_check( false );
#endif // #if defined( __FAST_MATH__ )

    // The barrier is what the wire's contraction invariance rests on: the audited home pins
    // the quantization's two roundings with SERIALIZE_FLOAT_FORCE_ROUND, so the wire bits do
    // not depend on the consumer's contraction flag -- a build at GCC's default
    // -ffp-contract=fast produces the same bytes and the same decoded bit patterns as one at
    // -ffp-contract=off (issues #92/#95; the conformance vectors hold this bit-exactly on
    // every build below). A toolchain that fuses THROUGH the barrier would take that
    // property back, so it is probed directly and refused by name, before a single vector
    // runs. The differential's negative controls guard the same property flag-independently
    // from the other side: if the audited home's roundings are ever fused, its decode
    // collapses onto the one-rounding sentinel, the divergence count drops to zero, and the
    // differential fails.
    if ( !serialize_test_fp_barrier_holds() )
    {
        printf( "This toolchain contracts floating point THROUGH SERIALIZE_FLOAT_FORCE_ROUND. The compressed\n"
                "float's quantization requires TWO distinct roundings on write and on read (STANDARD.md), and\n"
                "the barrier is what pins them under every contraction mode. On this build it does not hold, so\n"
                "the wire cannot be conformant. Rebuild with -ffp-contract=off.\n\n" );
        SerializeCheckHandler( "SERIALIZE_FLOAT_FORCE_ROUND does not hold on this toolchain", __FUNCTION__, __FILE__, __LINE__ );
    }
#endif // !SERIALIZE_NO_FLOAT

    // while ( 1 )
    {
        SERIALIZE_RUN_TEST( test_endian );
        SERIALIZE_RUN_TEST( test_bitpacker );
        SERIALIZE_RUN_TEST( test_bits_required );
        SERIALIZE_RUN_TEST( test_compile_time_bit_helpers );
        SERIALIZE_RUN_TEST( test_bits_required_metafunctions );
        SERIALIZE_RUN_TEST( test_bits_required64 );
        SERIALIZE_RUN_TEST( test_bits_required128 );
        SERIALIZE_RUN_TEST( test_zigzag );
        SERIALIZE_RUN_TEST( test_serialize );
        SERIALIZE_RUN_TEST( test_read_write );
        SERIALIZE_RUN_TEST( test_write_forms_wire_identical );
        SERIALIZE_RUN_TEST( test_serialize_integer_validation );
        SERIALIZE_RUN_TEST( test_serialize_degenerate_range );
        SERIALIZE_RUN_TEST( test_serialize_degenerate_range_64 );
    SERIALIZE_RUN_TEST( test_serialize_degenerate_range_128 );
        SERIALIZE_RUN_TEST( test_serialize_integer_full_range );
        SERIALIZE_RUN_TEST( test_serialize_int64_full_range );
        SERIALIZE_RUN_TEST( test_serialize_int64_validation );
        SERIALIZE_RUN_TEST( test_serialize_macro_arguments_evaluated_once );
        SERIALIZE_RUN_TEST( test_serialize_bytes_validation );
        SERIALIZE_RUN_TEST( test_string_read_validation );
        SERIALIZE_RUN_TEST( test_int_relative_validation );
    SERIALIZE_RUN_TEST( test_int_relative_non_canonical );
    SERIALIZE_RUN_TEST( test_int_relative_tiers );
    SERIALIZE_RUN_TEST( test_refusal_reasons );
    SERIALIZE_RUN_TEST( test_wide_integers_exact );
    SERIALIZE_RUN_TEST( test_read_stream_failure_is_terminal );
    SERIALIZE_RUN_TEST( test_serialize_reject );
    SERIALIZE_RUN_TEST( test_uniform_rules );
    SERIALIZE_RUN_TEST( test_ranged_read_destination_fit );
    SERIALIZE_RUN_TEST( test_copy_string );
        SERIALIZE_RUN_TEST( test_read_stream_initialize_padded );
        SERIALIZE_RUN_TEST( test_read_stream_bits_remaining );
#if !SERIALIZE_NO_FLOAT
        SERIALIZE_RUN_TEST( test_compressed_float_validation );
        SERIALIZE_RUN_TEST( test_compressed_float_top_of_range_clamp );
#endif // !SERIALIZE_NO_FLOAT
#if defined( SERIALIZE_DEBUG ) && ( defined( __unix__ ) || defined( __APPLE__ ) )
        SERIALIZE_RUN_TEST( test_assert_death_is_recognized );
#if !SERIALIZE_NO_FLOAT
        SERIALIZE_RUN_TEST( test_compressed_float_non_finite_asserts );
#endif // !SERIALIZE_NO_FLOAT
#endif
#if !SERIALIZE_NO_FLOAT
        SERIALIZE_RUN_TEST( test_compressed_float_precomputed_validation );
#if defined( SERIALIZE_DEBUG ) && ( defined( __unix__ ) || defined( __APPLE__ ) )
        SERIALIZE_RUN_TEST( test_compressed_float_precomputed_asserts );
#endif
#endif // !SERIALIZE_NO_FLOAT
        SERIALIZE_RUN_TEST( test_serialize_fixed );
        SERIALIZE_RUN_TEST( test_serialize_fixed_validation );
        SERIALIZE_RUN_TEST( test_serialize_fixed_matches_int64 );
        SERIALIZE_RUN_TEST( test_serialize_fixed_wide );
        SERIALIZE_RUN_TEST( test_serialize_fixed_wide_emulated );
        SERIALIZE_RUN_TEST( test_serialize_fixed_degenerate );
        SERIALIZE_RUN_TEST( test_serialize_uint128 );
        SERIALIZE_RUN_TEST( test_serialize_int128 );
        SERIALIZE_RUN_TEST( test_uint128_emulation );
        SERIALIZE_RUN_TEST( test_int128_emulation );
#if defined(__SIZEOF_INT128__)
        SERIALIZE_RUN_TEST( test_uint128_differential );
        SERIALIZE_RUN_TEST( test_int128_differential );
#endif // #if defined(__SIZEOF_INT128__)
#if defined( SERIALIZE_HAS_COMPILE_TIME_SURFACE )
        SERIALIZE_RUN_TEST( test_compile_time_bits_required );
        SERIALIZE_RUN_TEST( test_compile_time_int );
        SERIALIZE_RUN_TEST( test_compile_time_int64 );
        SERIALIZE_RUN_TEST( test_compile_time_degenerate_range );
        SERIALIZE_RUN_TEST( test_compile_time_bits );
        SERIALIZE_RUN_TEST( test_compile_time_int_validation );
        SERIALIZE_RUN_TEST( test_compile_time_int64_validation );
        SERIALIZE_RUN_TEST( test_compile_time_bits_validation );
        SERIALIZE_RUN_TEST( test_compile_time_destination_fit );
        SERIALIZE_RUN_TEST( test_compile_time_packet );
#endif // #if defined( SERIALIZE_HAS_COMPILE_TIME_SURFACE )
        SERIALIZE_RUN_TEST( test_golden_wire_format );
        SERIALIZE_RUN_TEST( test_end_of_stream );
        SERIALIZE_RUN_TEST( test_past_end_poison );
#if !SERIALIZE_NO_FLOAT
        SERIALIZE_RUN_TEST( test_compressed_float_conformance_nonzero_min );
        SERIALIZE_RUN_TEST( test_compressed_float_conformance_writer_fusion );
        SERIALIZE_RUN_TEST( test_compressed_float_precomputed_conformance );
        SERIALIZE_RUN_TEST( test_compressed_float_precomputed_differential );
        SERIALIZE_RUN_TEST( test_float_finite_kept_bit_exact );
        SERIALIZE_RUN_TEST( test_float_force_round_is_bit_exact );
        SERIALIZE_RUN_TEST( test_compressed_float_intermediates_are_float32 );
        SERIALIZE_RUN_TEST( test_float_non_finite_refused );
        SERIALIZE_RUN_TEST( test_compressed_float_decode_is_finite );
#endif // !SERIALIZE_NO_FLOAT
        SERIALIZE_RUN_TEST( test_golden_zero_length_bytes );
        SERIALIZE_RUN_TEST( test_zero_length_bytes_null_buffer );
        SERIALIZE_RUN_TEST( test_golden_zero_length_string );
        SERIALIZE_RUN_TEST( test_golden_unaligned_bytes );
        SERIALIZE_RUN_TEST( test_measure_bound );
        SERIALIZE_RUN_TEST( test_unaligned_writer );
        SERIALIZE_RUN_TEST( test_large_buffer );
        SERIALIZE_RUN_TEST( test_read_string_forwarding_stream );
        SERIALIZE_RUN_TEST( test_macro_local_names );
        SERIALIZE_RUN_TEST( test_fp_contract_on_skip_return_code );
    }
}

#endif // #if defined( SERIALIZE_ENABLE_TESTS ) && SERIALIZE_ENABLE_TESTS

#ifdef _MSC_VER
#pragma warning( pop )
#endif // #ifdef _MSC_VER

#endif // #ifndef SERIALIZE_H
