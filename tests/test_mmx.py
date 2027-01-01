"""Check MMX instructions against models in plain C, and how they share registers and tags with the x87."""
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import unittest

import x86_toolchain

PROGRAM = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef union { uint64_t q; uint8_t ub[ 8 ]; int8_t sb[ 8 ]; uint16_t uw[ 4 ]; int16_t sw[ 4 ]; uint32_t ud[ 2 ]; int32_t sd[ 2 ]; float f[ 2 ]; } mm;
typedef union { uint64_t q[ 2 ]; double d[ 2 ]; float f[ 4 ]; uint32_t ud[ 4 ]; } __attribute__( ( aligned( 16 ) ) ) xmm;
static int failures;
static void check( uint64_t got, uint64_t want, const char * what, uint64_t a, uint64_t b )
{
    if ( got != want && failures++ < 20 )
        printf( "failed: %s of %016llx and %016llx is %016llx, not %016llx\n", what, (unsigned long long) a, (unsigned long long) b,
                (unsigned long long) got, (unsigned long long) want );
}

static int64_t clamp( int64_t x, int64_t low, int64_t high ) { return ( x < low ) ? low : ( x > high ) ? high : x; }
#define SB( x ) clamp( x, -128, 127 )
#define UB( x ) clamp( x, 0, 255 )
#define SW( x ) clamp( x, -32768, 32767 )
#define UW( x ) clamp( x, 0, 65535 )

/* run the instruction with register and memory operands. each model sets r from a and b */
#define OP( name, model ) \
    static void test_##name( mm a, mm b ) \
    { \
        mm r, got; \
        r.q = 0; \
        model; \
        __asm__ volatile( "movq %1, %%mm1\n movq %2, %%mm6\n " #name " %%mm6, %%mm1\n movq %%mm1, %0" : "=m"( got ) : "m"( a ), "m"( b ) : "mm1", "mm6" ); \
        check( got.q, r.q, #name, a.q, b.q ); \
        __asm__ volatile( "movq %1, %%mm3\n " #name " %2, %%mm3\n movq %%mm3, %0" : "=m"( got ) : "m"( a ), "m"( b ) : "mm3" ); \
        check( got.q, r.q, #name " from memory", a.q, b.q ); \
    }
#define EACH( n, to, expression ) for ( int i = 0; i < n; i++ ) r.to[ i ] = expression
#define SHIFT( n, field, bits, expression ) EACH( n, field, ( b.q >= bits ) ? 0 : (uint64_t) a.field[ i ] expression b.q )
#define ARITHMETIC( n, field, bits ) EACH( n, field, a.field[ i ] >> ( ( b.q >= bits ) ? bits - 1 : b.q ) )

#define OPS( X ) \
    X( paddb, EACH( 8, ub, a.ub[ i ] + b.ub[ i ] ) ) \
    X( paddw, EACH( 4, uw, a.uw[ i ] + b.uw[ i ] ) ) \
    X( paddd, EACH( 2, ud, a.ud[ i ] + b.ud[ i ] ) ) \
    X( paddq, r.q = a.q + b.q ) \
    X( psubb, EACH( 8, ub, a.ub[ i ] - b.ub[ i ] ) ) \
    X( psubw, EACH( 4, uw, a.uw[ i ] - b.uw[ i ] ) ) \
    X( psubd, EACH( 2, ud, a.ud[ i ] - b.ud[ i ] ) ) \
    X( psubq, r.q = a.q - b.q ) \
    X( paddsb, EACH( 8, sb, SB( a.sb[ i ] + b.sb[ i ] ) ) ) \
    X( paddsw, EACH( 4, sw, SW( a.sw[ i ] + b.sw[ i ] ) ) ) \
    X( paddusb, EACH( 8, ub, UB( a.ub[ i ] + b.ub[ i ] ) ) ) \
    X( paddusw, EACH( 4, uw, UW( a.uw[ i ] + b.uw[ i ] ) ) ) \
    X( psubsb, EACH( 8, sb, SB( a.sb[ i ] - b.sb[ i ] ) ) ) \
    X( psubsw, EACH( 4, sw, SW( a.sw[ i ] - b.sw[ i ] ) ) ) \
    X( psubusb, EACH( 8, ub, UB( a.ub[ i ] - b.ub[ i ] ) ) ) \
    X( psubusw, EACH( 4, uw, UW( a.uw[ i ] - b.uw[ i ] ) ) ) \
    X( pmullw, EACH( 4, uw, (int32_t) a.sw[ i ] * b.sw[ i ] ) ) \
    X( pmulhw, EACH( 4, uw, ( (int32_t) a.sw[ i ] * b.sw[ i ] ) >> 16 ) ) \
    X( pmulhuw, EACH( 4, uw, ( (uint32_t) a.uw[ i ] * b.uw[ i ] ) >> 16 ) ) \
    X( pmuludq, r.q = (uint64_t) a.ud[ 0 ] * b.ud[ 0 ] ) \
    X( pmaddwd, EACH( 2, ud, (uint32_t) ( a.sw[ 2 * i ] * b.sw[ 2 * i ] ) + (uint32_t) ( a.sw[ 2 * i + 1 ] * b.sw[ 2 * i + 1 ] ) ) ) \
    X( psadbw, for ( int i = 0; i < 8; i++ ) r.q += ( a.ub[ i ] > b.ub[ i ] ) ? a.ub[ i ] - b.ub[ i ] : b.ub[ i ] - a.ub[ i ] ) \
    X( pavgb, EACH( 8, ub, ( a.ub[ i ] + b.ub[ i ] + 1 ) / 2 ) ) \
    X( pavgw, EACH( 4, uw, ( a.uw[ i ] + b.uw[ i ] + 1 ) / 2 ) ) \
    X( pminub, EACH( 8, ub, ( a.ub[ i ] < b.ub[ i ] ) ? a.ub[ i ] : b.ub[ i ] ) ) \
    X( pmaxub, EACH( 8, ub, ( a.ub[ i ] > b.ub[ i ] ) ? a.ub[ i ] : b.ub[ i ] ) ) \
    X( pminsw, EACH( 4, sw, ( a.sw[ i ] < b.sw[ i ] ) ? a.sw[ i ] : b.sw[ i ] ) ) \
    X( pmaxsw, EACH( 4, sw, ( a.sw[ i ] > b.sw[ i ] ) ? a.sw[ i ] : b.sw[ i ] ) ) \
    X( pand, r.q = a.q & b.q ) \
    X( pandn, r.q = ~a.q & b.q ) \
    X( por, r.q = a.q | b.q ) \
    X( pxor, r.q = a.q ^ b.q ) \
    X( pcmpeqb, EACH( 8, ub, -( a.ub[ i ] == b.ub[ i ] ) ) ) \
    X( pcmpeqw, EACH( 4, uw, -( a.uw[ i ] == b.uw[ i ] ) ) ) \
    X( pcmpeqd, EACH( 2, ud, -( a.ud[ i ] == b.ud[ i ] ) ) ) \
    X( pcmpgtb, EACH( 8, ub, -( a.sb[ i ] > b.sb[ i ] ) ) ) \
    X( pcmpgtw, EACH( 4, uw, -( a.sw[ i ] > b.sw[ i ] ) ) ) \
    X( pcmpgtd, EACH( 2, ud, -( a.sd[ i ] > b.sd[ i ] ) ) ) \
    X( punpcklbw, EACH( 8, ub, ( i & 1 ) ? b.ub[ i / 2 ] : a.ub[ i / 2 ] ) ) \
    X( punpcklwd, EACH( 4, uw, ( i & 1 ) ? b.uw[ i / 2 ] : a.uw[ i / 2 ] ) ) \
    X( punpckldq, EACH( 2, ud, ( i & 1 ) ? b.ud[ 0 ] : a.ud[ 0 ] ) ) \
    X( punpckhbw, EACH( 8, ub, ( i & 1 ) ? b.ub[ 4 + i / 2 ] : a.ub[ 4 + i / 2 ] ) ) \
    X( punpckhwd, EACH( 4, uw, ( i & 1 ) ? b.uw[ 2 + i / 2 ] : a.uw[ 2 + i / 2 ] ) ) \
    X( punpckhdq, EACH( 2, ud, ( i & 1 ) ? b.ud[ 1 ] : a.ud[ 1 ] ) ) \
    X( packsswb, EACH( 8, sb, SB( ( i < 4 ) ? a.sw[ i ] : b.sw[ i - 4 ] ) ) ) \
    X( packuswb, EACH( 8, ub, UB( ( i < 4 ) ? a.sw[ i ] : b.sw[ i - 4 ] ) ) ) \
    X( packssdw, EACH( 4, sw, SW( ( i < 2 ) ? a.sd[ i ] : b.sd[ i - 2 ] ) ) )

#define SHIFTS( X ) \
    X( psllw, SHIFT( 4, uw, 16, << ) ) \
    X( pslld, SHIFT( 2, ud, 32, << ) ) \
    X( psllq, r.q = ( b.q >= 64 ) ? 0 : a.q << b.q ) \
    X( psrlw, SHIFT( 4, uw, 16, >> ) ) \
    X( psrld, SHIFT( 2, ud, 32, >> ) ) \
    X( psrlq, r.q = ( b.q >= 64 ) ? 0 : a.q >> b.q ) \
    X( psraw, ARITHMETIC( 4, sw, 16 ) ) \
    X( psrad, ARITHMETIC( 2, sd, 32 ) )

OPS( OP )
SHIFTS( OP )

/* a shift by an immediate must match the same shift by a register, which has a model above */
#define IMMEDIATE( name, count ) \
    { \
        mm got, want, n; \
        n.q = count; \
        __asm__ volatile( "movq %2, %%mm0\n movq %%mm0, %%mm7\n " #name " $" #count ", %%mm7\n " #name " %3, %%mm0\n movq %%mm7, %0\n movq %%mm0, %1" \
                          : "=m"( got ), "=m"( want ) : "m"( a ), "m"( n ) : "mm0", "mm7" ); \
        check( got.q, want.q, #name " by an immediate", a.q, n.q ); \
    }
#define IMMEDIATES( name ) IMMEDIATE( name, 0 ) IMMEDIATE( name, 1 ) IMMEDIATE( name, 8 ) IMMEDIATE( name, 15 ) IMMEDIATE( name, 16 ) \
    IMMEDIATE( name, 31 ) IMMEDIATE( name, 32 ) IMMEDIATE( name, 63 ) IMMEDIATE( name, 64 ) IMMEDIATE( name, 255 )
static void immediate_shifts( mm a )
{
    IMMEDIATES( psllw ) IMMEDIATES( pslld ) IMMEDIATES( psllq ) IMMEDIATES( psrlw ) IMMEDIATES( psrld ) IMMEDIATES( psrlq ) IMMEDIATES( psraw ) IMMEDIATES( psrad )
}

#define SHUFFLE( order ) \
    { \
        mm got, r; \
        for ( int i = 0; i < 4; i++ ) \
            r.uw[ i ] = a.uw[ ( order >> ( 2 * i ) ) & 3 ]; \
        __asm__ volatile( "movq %1, %%mm2\n pshufw $" #order ", %%mm2, %%mm4\n movq %%mm4, %0" : "=m"( got ) : "m"( a ) : "mm2", "mm4" ); \
        check( got.q, r.q, "pshufw", a.q, order ); \
        __asm__ volatile( "pshufw $" #order ", %1, %%mm4\n movq %%mm4, %0" : "=m"( got ) : "m"( a ) : "mm4" ); \
        check( got.q, r.q, "pshufw from memory", a.q, order ); \
    }
#define WORD( n ) \
    { \
        mm got, r; \
        uint32_t word; \
        __asm__ volatile( "movq %1, %%mm5\n pextrw $" #n ", %%mm5, %0" : "=r"( word ) : "m"( a ) : "mm5" ); \
        check( word, a.uw[ n & 3 ], "pextrw", a.q, n ); \
        r = a; \
        r.uw[ n & 3 ] = b.uw[ 0 ]; \
        __asm__ volatile( "movq %1, %%mm5\n pinsrw $" #n ", %2, %%mm5\n movq %%mm5, %0" : "=m"( got ) : "m"( a ), "r"( b.ud[ 0 ] ) : "mm5" ); \
        check( got.q, r.q, "pinsrw", a.q, b.q ); \
        __asm__ volatile( "movq %1, %%mm5\n pinsrw $" #n ", %2, %%mm5\n movq %%mm5, %0" : "=m"( got ) : "m"( a ), "m"( b.uw[ 0 ] ) : "mm5" ); \
        check( got.q, r.q, "pinsrw from memory", a.q, b.q ); \
    }

static void moves( mm a, mm b )
{
    SHUFFLE( 0x00 ) SHUFFLE( 0x1b ) SHUFFLE( 0xe4 ) SHUFFLE( 0x93 ) SHUFFLE( 0xff )
    WORD( 0 ) WORD( 1 ) WORD( 2 ) WORD( 3 ) WORD( 7 )

    mm got, r;
    uint32_t low = 0, mask = 0, want = 0;
    __asm__ volatile( "movq %2, %%mm0\n movd %3, %%mm0\n movd %%mm0, %1\n movq %%mm0, %0" : "=m"( got ), "=r"( low ) : "m"( a ), "r"( b.ud[ 0 ] ) : "mm0" );
    check( got.q, b.ud[ 0 ], "movd to mmx clears the high half", a.q, b.q );
    check( low, b.ud[ 0 ], "movd from mmx", a.q, b.q );
    got = a;
    __asm__ volatile( "movd %1, %%mm0\n movd %%mm0, %0" : "+m"( got.ud[ 1 ] ) : "m"( b.ud[ 1 ] ) : "mm0" );
    r = a;
    r.ud[ 1 ] = b.ud[ 1 ];
    check( got.q, r.q, "movd to and from memory", a.q, b.q );
#ifdef __x86_64__
    uint64_t q = 0;
    __asm__ volatile( "movq %1, %%r9\n movq %%r9, %%mm0\n movq %%mm0, %%r10\n movq %%r10, %0" : "=r"( q ) : "r"( a.q ) : "mm0", "r9", "r10" );
    check( q, a.q, "movq to and from a register", a.q, 0 );
#endif
    /* the encoding of movq with the destination in r/m */
    __asm__ volatile( "movq %1, %%mm0\n movq %2, %%mm1\n .byte 0x0f, 0x7f, 0xc1\n movntq %%mm1, %0\n sfence" : "=m"( got ) : "m"( a ), "m"( b ) : "mm0", "mm1" );
    check( got.q, a.q, "movq mm, mm and movntq", a.q, b.q );

    for ( int i = 0; i < 8; i++ )
        want |= ( a.ub[ i ] >> 7 ) << i;
    __asm__ volatile( "movq %1, %%mm7\n pmovmskb %%mm7, %0" : "=r"( mask ) : "m"( a ) : "mm7" );
    check( mask, want, "pmovmskb", a.q, 0 );

    mm memory[ 3 ] = { a, a, a };
    void * p = memory + 1;
    r = a;
    for ( int i = 0; i < 8; i++ )
        if ( b.ub[ i ] & 0x80 )
            r.ub[ i ] = (uint8_t) ~a.ub[ i ];
    mm flipped;
    flipped.q = ~a.q;
    __asm__ volatile( "movq %1, %%mm2\n movq %2, %%mm3\n maskmovq %%mm3, %%mm2\n sfence" : "+D"( p ) : "m"( flipped ), "m"( b ) : "mm2", "mm3", "memory" );
    check( memory[ 1 ].q, r.q, "maskmovq", a.q, b.q );
    check( memory[ 0 ].q == a.q && memory[ 2 ].q == a.q, 1, "maskmovq only writes 8 bytes", a.q, b.q );

    xmm x = { { a.q, b.q } }, y = { { 1, 2 } };
    __asm__ volatile( "movdqa %2, %%xmm3\n movdq2q %%xmm3, %%mm5\n movdqa %1, %%xmm4\n movq2dq %%mm5, %%xmm4\n movdqa %%xmm4, %1\n movq %%mm5, %0"
                      : "=m"( got ), "+m"( y ) : "m"( x ) : "xmm3", "xmm4", "mm5" );
    check( got.q, a.q, "movdq2q", a.q, b.q );
    check( y.q[ 0 ], a.q, "movq2dq", a.q, b.q );
    check( y.q[ 1 ], 0, "movq2dq clears the high half", a.q, b.q );
}

static void conversions( void )
{
    /* for round to nearest, down, up, and toward zero. the last column is out of range */
    static const float from[ 5 ] = { 2.5f, -2.5f, 3.75f, -0.25f, 3e10f };
    static const int32_t want[ 4 ][ 5 ] = { { 2, -2, 4, 0, INT32_MIN }, { 2, -3, 3, -1, INT32_MIN }, { 3, -2, 4, 0, INT32_MIN }, { 2, -2, 3, 0, INT32_MIN } };
    for ( uint32_t mode = 0; mode < 4; mode++ )
        for ( int i = 0; i < 5; i++ )
        {
            int j = ( i + 1 ) % 5;
            uint32_t csr = 0x1f80 | ( mode << 13 ), usual = 0x1f80;
            __asm__ volatile( "emms" ); /* 32-bit code uses the x87 below */
            xmm f, d;
            mm r, t, got[ 6 ];
            f.f[ 0 ] = from[ i ]; f.f[ 1 ] = from[ j ]; f.f[ 2 ] = f.f[ 3 ] = 99;
            d.d[ 0 ] = from[ i ]; d.d[ 1 ] = from[ j ];
            r.sd[ 0 ] = want[ mode ][ i ]; r.sd[ 1 ] = want[ mode ][ j ];
            t.sd[ 0 ] = want[ 3 ][ i ]; t.sd[ 1 ] = want[ 3 ][ j ];
            __asm__ volatile( "ldmxcsr %1\n movaps %2, %%xmm1\n movapd %3, %%xmm2\n"
                              "cvtps2pi %%xmm1, %%mm0\n cvttps2pi %%xmm1, %%mm1\n cvtpd2pi %%xmm2, %%mm2\n cvttpd2pi %%xmm2, %%mm3\n cvtps2pi %2, %%mm4\n cvttpd2pi %3, %%mm5\n"
                              "movq %%mm0, %0\n movq %%mm1, 8+%0\n movq %%mm2, 16+%0\n movq %%mm3, 24+%0\n movq %%mm4, 32+%0\n movq %%mm5, 40+%0\n ldmxcsr %4"
                              : "=m"( got ) : "m"( csr ), "m"( f ), "m"( d ), "m"( usual ) : "xmm1", "xmm2", "mm0", "mm1", "mm2", "mm3", "mm4", "mm5" );
            check( got[ 0 ].q, r.q, "cvtps2pi", mode, i );
            check( got[ 1 ].q, t.q, "cvttps2pi", mode, i );
            check( got[ 2 ].q, r.q, "cvtpd2pi", mode, i );
            check( got[ 3 ].q, t.q, "cvttpd2pi", mode, i );
            check( got[ 4 ].q, r.q, "cvtps2pi from memory", mode, i );
            check( got[ 5 ].q, t.q, "cvttpd2pi from memory", mode, i );
        }

    mm a;
    a.sd[ 0 ] = -7;
    a.sd[ 1 ] = 16777217; /* rounds to 16777216 as a float */
    for ( int memory = 0; memory < 2; memory++ )
    {
        __asm__ volatile( "emms" );
        xmm s, d;
        s.f[ 0 ] = s.f[ 1 ] = 0; s.f[ 2 ] = 5; s.f[ 3 ] = 6;
        if ( memory )
            __asm__ volatile( "movaps %0, %%xmm1\n cvtpi2ps %2, %%xmm1\n cvtpi2pd %2, %%xmm2\n movaps %%xmm1, %0\n movapd %%xmm2, %1" : "+m"( s ), "=m"( d ) : "m"( a ) : "xmm1", "xmm2" );
        else
            __asm__ volatile( "movq %2, %%mm6\n movaps %0, %%xmm1\n cvtpi2ps %%mm6, %%xmm1\n cvtpi2pd %%mm6, %%xmm2\n movaps %%xmm1, %0\n movapd %%xmm2, %1" : "+m"( s ), "=m"( d ) : "m"( a ) : "xmm1", "xmm2", "mm6" );
        __asm__ volatile( "emms" );
        check( -7.0f == s.f[ 0 ] && 16777216.0f == s.f[ 1 ] && 5.0f == s.f[ 2 ] && 6.0f == s.f[ 3 ], 1, "cvtpi2ps", a.q, memory );
        check( -7.0 == d.d[ 0 ] && 16777217.0 == d.d[ 1 ], 1, "cvtpi2pd", a.q, memory );
    }
}

typedef struct { uint16_t control, r0, status, r1, tag, r2; uint32_t rest[ 4 ]; } environment;

static void x87( int is_qemu )
{
    mm a;
    a.q = 0x8123456789abcdefull;
    environment e;
    uint8_t f80[ 10 ];
    __asm__ volatile( "fninit\n fld1\n fld1\n movq %2, %%mm0\n fnstenv %0\n fstpt %1\n fninit" : "=m"( e ), "=m"( f80 ) : "m"( a ) : "mm0", "memory" );
    check( ( e.status >> 11 ) & 7, 0, "mmx sets the top of the x87 stack to 0", e.status, 0 );
    int empty = 0;
    for ( int i = 0; i < 8; i++ )
        empty += ( 3 == ( ( e.tag >> ( 2 * i ) ) & 3 ) );
    check( empty, 0, "mmx marks every x87 register valid", e.tag, 0 );
    uint64_t mantissa;
    uint16_t exponent;
    memcpy( &mantissa, f80, 8 );
    memcpy( &exponent, f80 + 8, 2 );
    check( mantissa, a.q, "st(0) has the mantissa from mm0", 0, 0 );
    if ( !is_qemu ) /* it leaves them alone */
        check( exponent, 0xffff, "writing mm0 sets the exponent's bits", 0, 0 );

    mm got;
    __asm__ volatile( "fninit\n fld1\n movq %%mm7, %0\n fninit" : "=m"( got ) : : "memory" );
    check( got.q, 0x8000000000000000ull, "mm7 has the mantissa of the first number pushed", 0, 0 );

    double sum = 0;
    __asm__ volatile( "fninit\n movq %2, %%mm3\n emms\n fnstenv %0\n fldenv %0\n fld1\n fld1\n faddp\n fstpl %1" : "=m"( e ), "=m"( sum ) : "m"( a ) : "mm3", "memory" );
    check( e.tag, 0xffff, "emms marks every x87 register empty", 0, 0 );
    check( 2.0 == sum, 1, "x87 math after emms", 0, 0 );
}

int main( int argc, char ** argv )
{
    (void) argv;
    uint32_t eax = 1, ebx, ecx = 0, edx;
    __asm__ volatile( "cpuid" : "+a"( eax ), "=b"( ebx ), "+c"( ecx ), "=d"( edx ) );
    check( ( edx >> 23 ) & 1, 1, "cpuid's mmx bit", 0, 0 );

    static const uint64_t edges[] = { 0, ~0ull, 0x8000800080008000ull, 0x7fff7fff7fff7fffull, 0x8080808080808080ull, 0x7f7f7f7f7f7f7f7full, 0x0101010101010101ull,
                                      0x8000000080000000ull, 0x7fffffff7fffffffull, 0x0001000100010001ull, 0x00ff00ff00ff00ffull, 0x8000000000000000ull,
                                      0x0123456789abcdefull, 0xfedcba9876543210ull, 0xffff8000ffff7fffull, 0x00007fff00008000ull };
    static const uint64_t counts[] = { 0, 1, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64, 200, 0x100000001ull, ~0ull };
    enum { edge_count = sizeof( edges ) / sizeof( edges[ 0 ] ), random_count = 2000 };
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    for ( int i = 0; i < edge_count * edge_count + random_count; i++ )
    {
        mm a, b;
        if ( i < edge_count * edge_count )
        {
            a.q = edges[ i / edge_count ];
            b.q = edges[ i % edge_count ];
        }
        else
        {
            seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
            a.q = seed;
            seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
            b.q = seed;
        }
        #define RUN( name, model ) test_##name( a, b );
        OPS( RUN )
        moves( a, b );
        b.q = counts[ i % ( sizeof( counts ) / sizeof( counts[ 0 ] ) ) ];
        SHIFTS( RUN )
        immediate_shifts( a );
    }
    conversions();
    x87( argc > 1 );
    __asm__ volatile( "emms" );
    if ( !failures )
        puts( "mmx tests passed" );
    return ( 0 != failures );
}
'''

# one of each instruction, to check that tracing them works
TRACE = r'''
int main( void )
{
    static unsigned long long m[ 2 ] __attribute__( ( aligned( 16 ) ) );
    __asm__ volatile( "movq %0, %%mm0\n movq %%mm0, %%mm1\n movd %%mm1, %%eax\n movd %%eax, %%mm2\n paddb %0, %%mm2\n punpcklwd %0, %%mm2\n"
                      "pshufw $27, %0, %%mm3\n psrlq $8, %%mm3\n psraw $3, %%mm3\n pinsrw $2, %0, %%mm3\n pextrw $1, %%mm3, %%ecx\n pmovmskb %%mm3, %%ecx\n"
                      "cvtpi2ps %%mm3, %%xmm0\n cvttpd2pi %0, %%mm4\n movdq2q %%xmm0, %%mm5\n movq2dq %%mm5, %%xmm1\n movntq %%mm5, %0\n psadbw %%mm5, %%mm6\n emms"
                      : "+m"( m ) :: "eax", "ecx", "xmm0", "xmm1", "mm0", "mm1", "mm2", "mm3", "mm4", "mm5", "mm6" );
    return 0;
}
'''
TRACED = ('movq mm0, [', 'movq mm1, mm0', 'movd eax, mm1', 'movd mm2, eax', 'paddb mm2, [', 'punpcklwd mm2, [', 'pshufw mm3, [', 'psrlq mm3, 0x8', 'psraw mm3, 0x3',
          'pinsrw mm3, [', 'pextrw ecx, mm3, 0x1', 'pmovmskb ecx, mm3', 'cvtpi2ps xmm0, mm3', 'cvttpd2pi mm4, [', 'movdq2q mm5, xmm0', 'movq2dq xmm1, mm5',
          'movntq [', 'psadbw mm6, mm5', 'emms')


class MMXTests(unittest.TestCase):
    def build(self, temp, bits, program):
        compiler = x86_toolchain.compiler(bits, 'gcc')
        emulator = Path(os.environ.get('X86_MMX_EMULATOR_%d' % bits, str(x86_toolchain.emulator(bits))))
        if not compiler.is_file() or not emulator.is_file():
            self.skipTest('Build the emulators and install the test toolchain')
        source, binary = Path(temp) / 'mmx.c', Path(temp) / 'mmx.elf'
        source.write_text(program)
        p = subprocess.run([str(compiler), '-O1', '-static', '-msse2', str(source), '-o', str(binary)], capture_output=True, text=True, timeout=120)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        return str(emulator), str(binary)

    def check(self, bits):
        with tempfile.TemporaryDirectory(prefix='x64-mmx-') as temp:
            emulator, binary = self.build(temp, bits, PROGRAM)
            commands = [[emulator, binary]]
            qemu = shutil.which('qemu-x86_64' if bits == 64 else 'qemu-i386')
            if qemu:
                commands.append([qemu, binary, 'qemu'])
            if platform.system() == 'Linux' and platform.machine() == 'x86_64':
                commands.append([binary]) # a real CPU
            for command in commands:
                p = subprocess.run(command, cwd=temp, capture_output=True, text=True, timeout=120)
                self.assertEqual(p.returncode, 0, command[0] + ': ' + p.stdout[:3000] + p.stderr)
                self.assertIn('mmx tests passed', p.stdout)

    def check_trace(self, bits):
        with tempfile.TemporaryDirectory(prefix='x64-mmx-') as temp:
            emulator, binary = self.build(temp, bits, TRACE)
            p = subprocess.run([emulator, '-t', '-i', binary], cwd=temp, capture_output=True, text=True, timeout=120)
            self.assertEqual(p.returncode, 0, p.stdout[:3000] + p.stderr)
            trace = (Path(temp) / (x86_toolchain.emulator_name(bits) + '.log')).read_text(errors='replace')
            for text in TRACED:
                self.assertIn(text, trace)

    def test_x64(self):
        self.check(64)

    def test_x32(self):
        self.check(32)

    def test_trace_x64(self):
        self.check_trace(64)

    def test_trace_x32(self):
        self.check_trace(32)


if __name__ == '__main__':
    unittest.main()
