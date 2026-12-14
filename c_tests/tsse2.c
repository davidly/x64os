// Tests SSE2 instructions that g++ and clang++ rarely or never generate on their own:
// word shifts by a register count, saturating and averaging byte/word arithmetic,
// pmaddwd, conversions that use the MXCSR rounding mode, non-temporal stores,
// maskmovdqu, and clflush. Inline assembly pins down the exact instructions and
// both register and memory operands; the intrinsics section covers compiler code.
// Inputs come through volatile memory so the compilers can't fold the results.

#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <emmintrin.h>

typedef uint8_t v16[ 16 ] __attribute__( ( aligned( 16 ) ) );

static volatile uint8_t edge_bytes[ 16 ] = { 0x00, 0x01, 0x7f, 0x80, 0x81, 0xfe, 0xff, 0x40,
                                             0xc0, 0x3f, 0x7e, 0x02, 0x55, 0xaa, 0x10, 0xf0 };
static volatile uint8_t other_bytes[ 16 ] = { 0xff, 0x01, 0x01, 0x80, 0xff, 0x02, 0x01, 0x40,
                                              0xc0, 0x41, 0x82, 0xfe, 0xab, 0x56, 0xf0, 0x10 };
static volatile uint32_t lcg_seed = 0x12345678;

static void load( v16 & dst, const volatile uint8_t * src )
{
    for ( int i = 0; i < 16; i++ )
        dst[ i ] = src[ i ];
}

static void show( const char * name, const v16 & v )
{
    printf( "%-22s", name );
    for ( int i = 15; i >= 0; i-- )
        printf( "%02x%s", v[ i ], ( 0 == ( i & 3 ) && 0 != i ) ? " " : "" );
    printf( "\n" );
}

static __m128i get( const v16 & v ) { return _mm_load_si128( (const __m128i *) v ); }
static void put( v16 & v, __m128i x ) { _mm_store_si128( (__m128i *) v, x ); }

// op xmm, xmm and op xmm, m128 forms of a two-operand SSE2 instruction
#define BINARY_OP( insn )                                                                         \
    static void test_##insn( const v16 & a, const v16 & b )                                     \
    {                                                                                             \
        __m128i x = get( a ), y = get( b );                                                       \
        __asm__( #insn " %1, %0" : "+x"( x ) : "x"( y ) );                                        \
        v16 r; put( r, x ); show( #insn " reg", r );                                              \
        x = get( a );                                                                             \
        __asm__( #insn " %1, %0" : "+x"( x ) : "m"( b ) );                                        \
        put( r, x ); show( #insn " mem", r );                                                     \
    }

BINARY_OP( paddsb )
BINARY_OP( paddsw )
BINARY_OP( paddusb )
BINARY_OP( paddusw )
BINARY_OP( psubsb )
BINARY_OP( psubsw )
BINARY_OP( pavgb )
BINARY_OP( pavgw )
BINARY_OP( pmaddwd )

static void test_word_shifts( const v16 & a )
{
    static volatile uint64_t counts[] = { 0, 1, 7, 15, 16, 255, 0x100000000ull };
    for ( size_t c = 0; c < sizeof( counts ) / sizeof( counts[ 0 ] ); c++ )
    {
        v16 count = { 0 };
        uint64_t n = counts[ c ];
        memcpy( count, &n, sizeof( n ) );
        count[ 8 ] = 0xff; // the high qword of the count operand is ignored
        printf( "shift count %#llx\n", (unsigned long long) n );
        __m128i x, cnt = get( count );
        v16 r;
        x = get( a ); __asm__( "psllw %1, %0" : "+x"( x ) : "x"( cnt ) ); put( r, x ); show( "  psllw reg", r );
        x = get( a ); __asm__( "psrlw %1, %0" : "+x"( x ) : "x"( cnt ) ); put( r, x ); show( "  psrlw reg", r );
        x = get( a ); __asm__( "psraw %1, %0" : "+x"( x ) : "x"( cnt ) ); put( r, x ); show( "  psraw reg", r );
        x = get( a ); __asm__( "psllw %1, %0" : "+x"( x ) : "m"( count ) ); put( r, x ); show( "  psllw mem", r );
        x = get( a ); __asm__( "psrlw %1, %0" : "+x"( x ) : "m"( count ) ); put( r, x ); show( "  psrlw mem", r );
        x = get( a ); __asm__( "psraw %1, %0" : "+x"( x ) : "m"( count ) ); put( r, x ); show( "  psraw mem", r );
    }
}

static void set_rounding( uint32_t mode ) // 0 nearest, 1 down, 2 up, 3 toward zero
{
    uint32_t csr;
    __asm__ volatile( "stmxcsr %0" : "=m"( csr ) );
    csr = ( csr & ~0x6000u ) | ( mode << 13 );
    __asm__ volatile( "ldmxcsr %0" : : "m"( csr ) );
}

static void test_conversions()
{
    static volatile float floats[] = { 0.5f, 1.5f, 2.5f, -0.5f, -1.5f, -2.5f, 2.4f, -2.6f,
                                       2147483520.0f, -2147483648.0f, 3.0e9f, -3.0e9f };
    static volatile uint32_t float_nan = 0x7fc00000;
    static volatile double doubles[] = { 0.5, 1.5, 2.5, -0.5, -2.5, 2.6, 2147483647.4, 2147483647.5,
                                         -2147483648.4, -2147483648.6, 1.0e10, -1.0e300 };
    static const char * modes[] = { "nearest", "down", "up", "zero" };

    for ( uint32_t mode = 0; mode < 4; mode++ )
    {
        printf( "rounding %s\n", modes[ mode ] );
        set_rounding( mode );
        for ( size_t i = 0; i < sizeof( floats ) / sizeof( floats[ 0 ] ); i += 4 )
        {
            float f[ 4 ] __attribute__( ( aligned( 16 ) ) ) = { floats[ i ], floats[ i + 1 ], floats[ i + 2 ], floats[ i + 3 ] };
            __m128 in = _mm_load_ps( f );
            __m128i out;
            __asm__ volatile( "cvtps2dq %1, %0" : "=x"( out ) : "x"( in ) );
            v16 r; put( r, out ); show( "  cvtps2dq reg", r );
            __asm__ volatile( "cvtps2dq %1, %0" : "=x"( out ) : "m"( f ) );
            put( r, out ); show( "  cvtps2dq mem", r );
        }
        {
            float f[ 4 ] __attribute__( ( aligned( 16 ) ) ) = { 1.0f, 0.0f, -7.5f, 0.0f };
            memcpy( &f[ 1 ], (const void *) &float_nan, sizeof( float ) );
            __m128i out;
            __asm__ volatile( "cvtps2dq %1, %0" : "=x"( out ) : "m"( f ) );
            v16 r; put( r, out ); show( "  cvtps2dq nan", r );
        }
        for ( size_t i = 0; i < sizeof( doubles ) / sizeof( doubles[ 0 ] ); i += 2 )
        {
            double d[ 2 ] __attribute__( ( aligned( 16 ) ) ) = { doubles[ i ], doubles[ i + 1 ] };
            __m128i out = _mm_set1_epi32( -1 ); // the high qword must be zeroed
            __asm__ volatile( "cvtpd2dq %1, %0" : "+x"( out ) : "x"( _mm_load_pd( d ) ) );
            v16 r; put( r, out ); show( "  cvtpd2dq reg", r );
            out = _mm_set1_epi32( -1 );
            __asm__ volatile( "cvtpd2dq %1, %0" : "+x"( out ) : "m"( d ) );
            put( r, out ); show( "  cvtpd2dq mem", r );
        }
    }
    set_rounding( 0 );

    // These two existing instructions must also zero the high qword.
    double d[ 2 ] __attribute__( ( aligned( 16 ) ) ) = { doubles[ 1 ], doubles[ 5 ] };
    __m128i out = _mm_set1_epi32( -1 );
    __asm__( "cvttpd2dq %1, %0" : "+x"( out ) : "m"( d ) );
    v16 r; put( r, out ); show( "cvttpd2dq", r );
    __m128 outf = _mm_castsi128_ps( _mm_set1_epi32( -1 ) );
    __asm__( "cvtpd2ps %1, %0" : "+x"( outf ) : "m"( d ) );
    put( r, _mm_castps_si128( outf ) ); show( "cvtpd2ps", r );
}

static void test_stores( const v16 & a, const v16 & b )
{
    v16 dst;
    memset( dst, 0xee, sizeof( dst ) );
    __m128i x = get( a );
    __asm__ volatile( "movntps %1, %0" : "=m"( dst ) : "x"( x ) );
    show( "movntps", dst );
    memset( dst, 0xee, sizeof( dst ) );
    __asm__ volatile( "movntpd %1, %0" : "=m"( dst ) : "x"( get( b ) ) );
    show( "movntpd", dst );

    memset( dst, 0xee, sizeof( dst ) );
    uint32_t value32 = 0x89abcdef ^ lcg_seed;
    __asm__ volatile( "movnti %1, %0" : "=m"( * (uint32_t *) &dst[ 4 ] ) : "r"( value32 ) );
#ifdef __x86_64__
    uint64_t value64 = 0x0123456789abcdefull ^ lcg_seed;
    __asm__ volatile( "movnti %1, %0" : "=m"( * (uint64_t *) &dst[ 8 ] ) : "r"( value64 ) );
#else
    memset( &dst[ 8 ], 0, 8 );
#endif
    __asm__ volatile( "sfence" ::: "memory" );
    show( "movnti", dst );

    // maskmovdqu stores the bytes of the data whose mask byte has its high bit set, to [rdi]
    memset( dst, 0xee, sizeof( dst ) );
    __m128i data = get( a ), mask = get( b );
    void * p = dst;
    __asm__ volatile( "maskmovdqu %1, %0" : : "x"( data ), "x"( mask ), "D"( p ) : "memory" );
    show( "maskmovdqu", dst );

    __asm__ volatile( "clflush %0" : : "m"( dst[ 3 ] ) : "memory" );
    show( "after clflush", dst );
}

static uint32_t lcg( uint32_t & s ) { s = s * 1664525u + 1013904223u; return s; }

// Compiler-generated code for the same operations, checked against scalar C.
static int test_intrinsics()
{
    uint32_t s = lcg_seed;
    int errors = 0;
    uint32_t sum = 0;
    for ( int iteration = 0; iteration < 200; iteration++ )
    {
        v16 a, b, r;
        for ( int i = 0; i < 16; i++ ) { a[ i ] = (uint8_t) ( lcg( s ) >> 24 ); b[ i ] = (uint8_t) ( lcg( s ) >> 24 ); }
        __m128i x = get( a ), y = get( b );
        int16_t wa[ 8 ], wb[ 8 ], wr[ 8 ];
        memcpy( wa, a, 16 ); memcpy( wb, b, 16 );

        put( r, _mm_adds_epi8( x, y ) );
        for ( int i = 0; i < 16; i++ ) { int v = (int8_t) a[ i ] + (int8_t) b[ i ]; v = v > 127 ? 127 : v < -128 ? -128 : v; errors += ( (int8_t) r[ i ] != v ); }
        put( r, _mm_adds_epu8( x, y ) );
        for ( int i = 0; i < 16; i++ ) { int v = a[ i ] + b[ i ]; v = v > 255 ? 255 : v; errors += ( r[ i ] != v ); }
        put( r, _mm_subs_epi8( x, y ) );
        for ( int i = 0; i < 16; i++ ) { int v = (int8_t) a[ i ] - (int8_t) b[ i ]; v = v > 127 ? 127 : v < -128 ? -128 : v; errors += ( (int8_t) r[ i ] != v ); }
        put( r, _mm_avg_epu8( x, y ) );
        for ( int i = 0; i < 16; i++ ) errors += ( r[ i ] != ( ( a[ i ] + b[ i ] + 1 ) >> 1 ) );

        put( r, _mm_adds_epi16( x, y ) ); memcpy( wr, r, 16 );
        for ( int i = 0; i < 8; i++ ) { int v = wa[ i ] + wb[ i ]; v = v > 32767 ? 32767 : v < -32768 ? -32768 : v; errors += ( wr[ i ] != v ); }
        put( r, _mm_adds_epu16( x, y ) ); memcpy( wr, r, 16 );
        for ( int i = 0; i < 8; i++ ) { int v = (uint16_t) wa[ i ] + (uint16_t) wb[ i ]; v = v > 65535 ? 65535 : v; errors += ( (uint16_t) wr[ i ] != v ); }
        put( r, _mm_subs_epi16( x, y ) ); memcpy( wr, r, 16 );
        for ( int i = 0; i < 8; i++ ) { int v = wa[ i ] - wb[ i ]; v = v > 32767 ? 32767 : v < -32768 ? -32768 : v; errors += ( wr[ i ] != v ); }
        put( r, _mm_avg_epu16( x, y ) ); memcpy( wr, r, 16 );
        for ( int i = 0; i < 8; i++ ) errors += ( (uint16_t) wr[ i ] != ( ( (uint16_t) wa[ i ] + (uint16_t) wb[ i ] + 1 ) >> 1 ) );

        put( r, _mm_madd_epi16( x, y ) );
        int32_t dr[ 4 ]; memcpy( dr, r, 16 );
        for ( int i = 0; i < 4; i++ ) errors += ( dr[ i ] != (int32_t) (uint32_t) ( (int64_t) wa[ 2 * i ] * wb[ 2 * i ] + (int64_t) wa[ 2 * i + 1 ] * wb[ 2 * i + 1 ] ) );

        int count = b[ 0 ] & 15;
        __m128i cnt = _mm_cvtsi32_si128( count );
        put( r, _mm_sll_epi16( x, cnt ) ); memcpy( wr, r, 16 );
        for ( int i = 0; i < 8; i++ ) errors += ( (uint16_t) wr[ i ] != (uint16_t) ( (uint16_t) wa[ i ] << count ) );
        put( r, _mm_srl_epi16( x, cnt ) ); memcpy( wr, r, 16 );
        for ( int i = 0; i < 8; i++ ) errors += ( (uint16_t) wr[ i ] != (uint16_t) ( (uint16_t) wa[ i ] >> count ) );
        put( r, _mm_sra_epi16( x, cnt ) ); memcpy( wr, r, 16 );
        for ( int i = 0; i < 8; i++ ) errors += ( wr[ i ] != (int16_t) ( wa[ i ] >> count ) );

        float f[ 4 ];
        for ( int i = 0; i < 4; i++ ) f[ i ] = (float) (int16_t) ( lcg( s ) >> 16 ) / 8.0f;
        put( r, _mm_cvtps_epi32( _mm_loadu_ps( f ) ) );
        memcpy( dr, r, 16 );
        for ( int i = 0; i < 4; i++ ) errors += ( dr[ i ] != (int32_t) __builtin_nearbyintf( f[ i ] ) );

        for ( int i = 0; i < 16; i++ ) sum = sum * 31 + r[ i ];
    }
    printf( "intrinsics: %d errors, checksum %08x\n", errors, sum );
    return errors;
}

int main()
{
    v16 a, b;
    load( a, edge_bytes );
    load( b, other_bytes );
    show( "a", a );
    show( "b", b );

    test_paddsb( a, b );
    test_paddsw( a, b );
    test_paddusb( a, b );
    test_paddusw( a, b );
    test_psubsb( a, b );
    test_psubsw( a, b );
    test_pavgb( a, b );
    test_pavgw( a, b );
    test_pmaddwd( a, b );
    {
        v16 big; // 0x8000 * 0x8000 + 0x8000 * 0x8000 wraps to 0x80000000
        for ( int i = 0; i < 16; i += 2 ) { big[ i ] = 0x00; big[ i + 1 ] = (uint8_t) ( 0x80 | ( lcg_seed & 0 ) ); }
        test_pmaddwd( big, big );
    }
    test_word_shifts( a );
    test_conversions();
    test_stores( a, b );
    int errors = test_intrinsics();

    printf( "tsse2 %s\n", errors ? "failed" : "completed with great success" );
    return errors ? 1 : 0;
}
