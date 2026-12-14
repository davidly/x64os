// Tests x87 instructions that g++ and clang++ rarely or never generate on their own: fprem and fprem1 with their
// quotient bits and partial remainders, fxam, fxtract, fscale, the load-constant instructions in each rounding
// mode, f2xm1 and fyl2xp1 accuracy, fsin/fcos/fsincos/fptan accuracy and range, the tag word, fnstenv/fldenv and
// fnsave/frstor in their 28/108-byte and 14/94-byte forms, fxsave/fxrstor, ffree/ffreep, fbstp, the
// undocumented register aliases (fstp1, fcom2, fcomp3, fxch4, fcomp5, fxch7, fstp8, fstp9), and the
// feni/fdisi/fsetpm no-ops. Each test runs in one asm statement that starts with fninit, so the stack is known.
// Values go in and out as raw 80-bit images so neither compiler can fold or round them.
// Run with an argument to also print the raw results of f2xm1 and fyl2xp1.

#include <stdio.h>
#include <stdint.h>
#include <string.h>

struct x80 { uint8_t b[ 10 ]; };

#define X87_CLOBBERS "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)", "memory"

// fxrstor loads every xmm register. 32-bit builds without sse can't name them, and don't use them
#if defined( __x86_64__ )
    #define XMM_CLOBBERS , "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", \
                           "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"
#elif defined( __SSE__ )
    #define XMM_CLOBBERS , "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7"
#else
    #define XMM_CLOBBERS
#endif

static bool verbose = false;
static int errors = 0;

static x80 X( uint16_t se, uint64_t sig )
{
    x80 r;
    memcpy( r.b, &sig, 8 );
    memcpy( r.b + 8, &se, 2 );
    return r;
}

static uint16_t se_of( const x80 & v ) { uint16_t se; memcpy( &se, v.b + 8, 2 ); return se; }
static uint64_t sig_of( const x80 & v ) { uint64_t s; memcpy( &s, v.b, 8 ); return s; }

static void px( const char * name, const x80 & v )
{
    printf( "%-26s %04x %016llx\n", name, se_of( v ), (unsigned long long) sig_of( v ) );
}

// condition codes as c3 c2 c1 c0, then the exception flags
static void psw( const char * name, uint16_t sw )
{
    printf( "%-26s c3c2c1c0 %d%d%d%d  exceptions %02x\n", name, ( sw >> 14 ) & 1, ( sw >> 10 ) & 1, ( sw >> 9 ) & 1,
            ( sw >> 8 ) & 1, sw & 0x3f );
}

static const x80 one = X( 0x3fff, 0x8000000000000000ull );
static const x80 two = X( 0x4000, 0x8000000000000000ull );
static const x80 three = X( 0x4000, 0xc000000000000000ull );
static const x80 seven = X( 0x4001, 0xe000000000000000ull );
static const x80 pos_zero = X( 0x0000, 0 );
static const x80 neg_zero = X( 0x8000, 0 );
static const x80 pos_inf = X( 0x7fff, 0x8000000000000000ull );
static const x80 neg_inf = X( 0xffff, 0x8000000000000000ull );
static const x80 qnan = X( 0x7fff, 0xc000000000001234ull );
static const x80 snan = X( 0x7fff, 0x8000000000005678ull );
static const x80 denormal = X( 0x0000, 0x0000000000012345ull );
static const x80 unnormal = X( 0x4000, 0x4000000000000000ull );

//////////////////////////////////////////////////////////////////////////////////////////////////////

static void test_constants()
{
    static const uint16_t cws[ 4 ] = { 0x037f, 0x077f, 0x0b7f, 0x0f7f }; // nearest, down, up, truncate
    static const char * names[ 4 ] = { "nearest", "down", "up", "truncate" };
    for ( int m = 0; m < 4; m++ )
    {
        x80 r[ 7 ];
        #define LOAD_CONSTANT( insn, out ) \
            __asm__ volatile( "fninit\n fldcw %1\n " insn "\n fstpt %0\n fninit\n" : "=m"( out ) : "m"( cws[ m ] ) : X87_CLOBBERS )
        LOAD_CONSTANT( "fld1", r[ 0 ] );
        LOAD_CONSTANT( "fldl2t", r[ 1 ] );
        LOAD_CONSTANT( "fldl2e", r[ 2 ] );
        LOAD_CONSTANT( "fldpi", r[ 3 ] );
        LOAD_CONSTANT( "fldlg2", r[ 4 ] );
        LOAD_CONSTANT( "fldln2", r[ 5 ] );
        LOAD_CONSTANT( "fldz", r[ 6 ] );
        static const char * cn[ 7 ] = { "fld1", "fldl2t", "fldl2e", "fldpi", "fldlg2", "fldln2", "fldz" };
        for ( int i = 0; i < 7; i++ )
        {
            char name[ 40 ];
            snprintf( name, sizeof( name ), "%s %s", cn[ i ], names[ m ] );
            px( name, r[ i ] );
        }
    }
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

static uint16_t prem_step( const x80 & a, const x80 & b, x80 & r, bool ieee )
{
    uint16_t sw;
    if ( ieee )
        __asm__ volatile( "fninit\n fldt %3\n fldt %2\n fprem1\n fnstsw %%ax\n fstpt %0\n fninit\n"
                          : "=m"( r ), "=&a"( sw ) : "m"( a ), "m"( b ) : X87_CLOBBERS );
    else
        __asm__ volatile( "fninit\n fldt %3\n fldt %2\n fprem\n fnstsw %%ax\n fstpt %0\n fninit\n"
                          : "=m"( r ), "=&a"( sw ) : "m"( a ), "m"( b ) : X87_CLOBBERS );
    return sw;
}

static uint16_t prem_loop( const x80 & a, const x80 & b, x80 & r, bool ieee, uint32_t & steps )
{
    uint16_t sw;
    uint32_t n = 0;
    if ( ieee )
        __asm__ volatile( "fninit\n fldt %4\n fldt %3\n"
                          "1:\n fprem1\n incl %2\n fnstsw %%ax\n testw $0x400, %%ax\n jnz 1b\n"
                          "fstpt %0\n fninit\n"
                          : "=m"( r ), "=&a"( sw ), "+r"( n ) : "m"( a ), "m"( b ) : X87_CLOBBERS, "cc" );
    else
        __asm__ volatile( "fninit\n fldt %4\n fldt %3\n"
                          "1:\n fprem\n incl %2\n fnstsw %%ax\n testw $0x400, %%ax\n jnz 1b\n"
                          "fstpt %0\n fninit\n"
                          : "=m"( r ), "=&a"( sw ), "+r"( n ) : "m"( a ), "m"( b ) : X87_CLOBBERS, "cc" );
    steps = n;
    return sw;
}

static void show_prem( const char * name, const x80 & a, const x80 & b, bool ieee )
{
    x80 r;
    uint16_t sw = prem_step( a, b, r, ieee );
    char line[ 60 ];
    snprintf( line, sizeof( line ), "%s %s", ieee ? "fprem1" : "fprem", name );
    px( line, r );
    psw( "", sw );
}

static void show_prem_loop( const char * name, const x80 & a, const x80 & b, bool ieee )
{
    x80 r;
    uint32_t steps;
    uint16_t sw = prem_loop( a, b, r, ieee, steps );
    char line[ 60 ];
    snprintf( line, sizeof( line ), "%s loop %s", ieee ? "fprem1" : "fprem", name );
    px( line, r );
    printf( "%-26s steps %u\n", "", steps );
    psw( "", sw );
}

static void test_prem()
{
    const x80 ten = X( 0x4002, 0xa000000000000000ull );
    const x80 neg_ten = X( 0xc002, 0xa000000000000000ull );
    const x80 four = X( 0x4001, 0x8000000000000000ull );
    const x80 six = X( 0x4001, 0xc000000000000000ull );
    const x80 eight = X( 0x4002, 0x8000000000000000ull );
    const x80 e30 = X( 0x4062, 0xc9f2c9cd04674edfull );   // 1e30
    const x80 e4000 = X( 0x73e6, 0xd1ba8323fe558c61ull ); // 1e4000
    const x80 five_half = X( 0x4001, 0xb000000000000000ull );
    const x80 one_quarter = X( 0x3fff, 0xa000000000000000ull ); // 1.25
    const x80 tiny = X( 0x0001, 0x8000000000000000ull );        // smallest normal
    const x80 big_den = X( 0x0000, 0x7fffffffffffffffull );     // largest denormal
    const x80 pi = X( 0x4000, 0xc90fdaa22168c235ull );

    for ( int ieee = 0; ieee <= 1; ieee++ )
    {
        show_prem( "10, 3", ten, three, ieee );
        show_prem( "-10, 3", neg_ten, three, ieee );
        show_prem( "7, 3", seven, three, ieee );
        show_prem( "8, 3", eight, three, ieee );
        show_prem( "6, 4", six, four, ieee );
        show_prem( "3, 4", three, four, ieee );
        show_prem( "2, 4", two, four, ieee );
        show_prem( "1, 4", one, four, ieee );
        show_prem( "5.5, 1.25", five_half, one_quarter, ieee );
        show_prem( "1e30, 3", e30, three, ieee );
        show_prem_loop( "1e30, 3", e30, three, ieee );
        show_prem_loop( "1e4000, 7", e4000, seven, ieee );
        show_prem_loop( "1e4000, pi", e4000, pi, ieee );
        show_prem( "denormal, tiny", big_den, tiny, ieee );
        show_prem( "tiny, denormal", tiny, denormal, ieee );
        show_prem( "3, denormal", three, denormal, ieee );
        show_prem( "7, inf", seven, pos_inf, ieee );
        show_prem( "-0, 3", neg_zero, three, ieee );
        show_prem( "inf, 3", pos_inf, three, ieee );
        show_prem( "3, 0", three, pos_zero, ieee );
        show_prem( "qnan, 3", qnan, three, ieee );
        show_prem( "3, snan", three, snan, ieee );
    }
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

static uint16_t fxam_of( const x80 & a )
{
    uint16_t sw;
    __asm__ volatile( "fninit\n fldt %1\n fxam\n fnstsw %%ax\n fninit\n" : "=&a"( sw ) : "m"( a ) : X87_CLOBBERS );
    return sw;
}

static void test_fxam()
{
    const x80 neg_three = X( 0xc000, 0xc000000000000000ull );
    const x80 neg_denormal = X( 0x8000, 0x0000000000000001ull );
    struct { const char * name; x80 v; } cases[] = {
        { "fxam 3", three }, { "fxam -3", neg_three }, { "fxam +0", pos_zero }, { "fxam -0", neg_zero },
        { "fxam denormal", denormal }, { "fxam -denormal", neg_denormal }, { "fxam +inf", pos_inf },
        { "fxam -inf", neg_inf }, { "fxam qnan", qnan }, { "fxam snan", snan },
    };
    for ( size_t i = 0; i < sizeof( cases ) / sizeof( cases[ 0 ] ); i++ )
        psw( cases[ i ].name, fxam_of( cases[ i ].v ) & 0x4700 );

    uint16_t sw;
    __asm__ volatile( "fninit\n fxam\n fnstsw %%ax\n" : "=&a"( sw ) : : X87_CLOBBERS );
    psw( "fxam empty", sw & 0x4500 ); // c1 is the sign of whatever the empty register holds
    __asm__ volatile( "fninit\n fld1\n ffree %%st(0)\n fxam\n fnstsw %%ax\n fninit\n" : "=&a"( sw ) : : X87_CLOBBERS );
    psw( "fxam freed", sw & 0x4500 );
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

static void test_fxtract()
{
    const x80 neg_three_eighths = X( 0xbffd, 0xc000000000000000ull );
    struct { const char * name; x80 v; } cases[] = {
        { "8", X( 0x4002, 0x8000000000000000ull ) }, { "-0.375", neg_three_eighths }, { "denormal", denormal },
        { "+0", pos_zero }, { "-0", neg_zero }, { "-inf", neg_inf }, { "qnan", qnan }, { "snan", snan },
    };
    for ( size_t i = 0; i < sizeof( cases ) / sizeof( cases[ 0 ] ); i++ )
    {
        x80 sig, exp;
        uint16_t sw;
        __asm__ volatile( "fninit\n fldt %3\n fxtract\n fnstsw %%ax\n fstpt %0\n fstpt %1\n fninit\n"
                          : "=m"( sig ), "=m"( exp ), "=&a"( sw ) : "m"( cases[ i ].v ) : X87_CLOBBERS );
        char name[ 60 ];
        snprintf( name, sizeof( name ), "fxtract %s sig", cases[ i ].name );
        px( name, sig );
        snprintf( name, sizeof( name ), "fxtract %s exp", cases[ i ].name );
        px( name, exp );
        psw( "", sw & 0x403f );
    }
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

static void test_fscale()
{
    const x80 one_half = X( 0x3fff, 0xc000000000000000ull );        // 1.5
    const x80 three_seven = X( 0x4000, 0xeccccccccccccccdull );     // 3.7
    const x80 neg_three_seven = X( 0xc000, 0xeccccccccccccccdull ); // -3.7
    const x80 e10 = X( 0x4020, 0x9502f90000000000ull );             // 1e10
    const x80 neg_e10 = X( 0xc020, 0x9502f90000000000ull );
    struct { const char * name; x80 a, b; } cases[] = {
        { "1.5, 3.7", one_half, three_seven }, { "1.5, -3.7", one_half, neg_three_seven },
        { "3, +inf", three, pos_inf }, { "3, -inf", three, neg_inf }, { "0, +inf", pos_zero, pos_inf },
        { "-0, -inf", neg_zero, neg_inf }, { "inf, -inf", pos_inf, neg_inf }, { "-inf, 3", neg_inf, three },
        { "3, 1e10", three, e10 }, { "-3, -1e10", X( 0xc000, 0xc000000000000000ull ), neg_e10 },
        { "qnan, 3", qnan, three },
    };
    for ( size_t i = 0; i < sizeof( cases ) / sizeof( cases[ 0 ] ); i++ )
    {
        x80 r;
        uint16_t sw;
        __asm__ volatile( "fninit\n fldt %3\n fldt %2\n fscale\n fnstsw %%ax\n fstpt %0\n fninit\n"
                          : "=m"( r ), "=&a"( sw ) : "m"( cases[ i ].a ), "m"( cases[ i ].b ) : X87_CLOBBERS );
        char name[ 60 ];
        snprintf( name, sizeof( name ), "fscale %s", cases[ i ].name );
        px( name, r );
        psw( "", sw & 0x0001 ); // just invalid. overflow and underflow aren't emulated
    }
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

static void test_trig_range()
{
    const x80 big = X( 0x403e, 0x8000000000000000ull ); // 2^63
    const x80 below = X( 0x403d, 0xffffffffffffffffull );
    struct { const char * name; x80 v; } cases[] = { { "2^63", big }, { "-2^63", X( 0xc03e, 0x8000000000000000ull ) } };
    for ( size_t i = 0; i < sizeof( cases ) / sizeof( cases[ 0 ] ); i++ )
    {
        x80 r;
        uint16_t sw;
        char name[ 60 ];
        __asm__ volatile( "fninit\n fldt %2\n fsin\n fnstsw %%ax\n fstpt %0\n fninit\n" : "=m"( r ), "=&a"( sw ) : "m"( cases[ i ].v ) : X87_CLOBBERS );
        snprintf( name, sizeof( name ), "fsin %s", cases[ i ].name ); px( name, r ); psw( "", sw & 0x0400 );
        __asm__ volatile( "fninit\n fldt %2\n fcos\n fnstsw %%ax\n fstpt %0\n fninit\n" : "=m"( r ), "=&a"( sw ) : "m"( cases[ i ].v ) : X87_CLOBBERS );
        snprintf( name, sizeof( name ), "fcos %s", cases[ i ].name ); px( name, r ); psw( "", sw & 0x0400 );

        uint16_t sw2;
        uint32_t depth;
        __asm__ volatile( "fninit\n fldt %3\n fsincos\n fnstsw %%ax\n fnstsw %1\n fstpt %0\n fninit\n"
                          : "=m"( r ), "=m"( sw2 ), "=&a"( sw ) : "m"( cases[ i ].v ) : X87_CLOBBERS );
        depth = ( 8 - ( ( sw2 >> 11 ) & 7 ) ) & 7;
        snprintf( name, sizeof( name ), "fsincos %s", cases[ i ].name ); px( name, r );
        printf( "%-26s c2 %d depth %u\n", "", ( sw >> 10 ) & 1, depth );
        __asm__ volatile( "fninit\n fldt %3\n fptan\n fnstsw %%ax\n fnstsw %1\n fstpt %0\n fninit\n"
                          : "=m"( r ), "=m"( sw2 ), "=&a"( sw ) : "m"( cases[ i ].v ) : X87_CLOBBERS );
        depth = ( 8 - ( ( sw2 >> 11 ) & 7 ) ) & 7;
        snprintf( name, sizeof( name ), "fptan %s", cases[ i ].name ); px( name, r );
        printf( "%-26s c2 %d depth %u\n", "", ( sw >> 10 ) & 1, depth );
    }

    // in range: c2 is cleared, and fsincos and fptan push a second value
    uint16_t sw, sw2;
    __asm__ volatile( "fninit\n fldt %2\n fsin\n fnstsw %%ax\n fninit\n fldt %2\n fsincos\n fnstsw %0\n fninit\n" : "=m"( sw2 ), "=&a"( sw ) : "m"( below ) : X87_CLOBBERS );
    printf( "%-26s c2 %d %d depth %u\n", "fsin, fsincos below 2^63", ( sw >> 10 ) & 1, ( sw2 >> 10 ) & 1, ( 8 - ( ( sw2 >> 11 ) & 7 ) ) & 7 );
    __asm__ volatile( "fninit\n fldt %2\n fptan\n fnstsw %%ax\n fstp %%st(0)\n fcos\n fnstsw %0\n fninit\n" : "=m"( sw2 ), "=&a"( sw ) : "m"( one ) : X87_CLOBBERS );
    printf( "%-26s c2 %d %d\n", "fptan, fcos 1", ( sw >> 10 ) & 1, ( sw2 >> 10 ) & 1 );
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

// f2xm1 and fyl2xp1 must be within 2 units in the last place of the correctly rounded results, computed with
// 60 decimal digits. The old emulation lost most of the precision for tiny inputs. check_status also checks C1 and
// the precision exception.

static int64_t ulps( const x80 & a, const x80 & b )
{
    if ( se_of( a ) != se_of( b ) )
    {
        // adjacent binades: measure in units of the smaller one
        if ( ( se_of( a ) & 0x8000 ) != ( se_of( b ) & 0x8000 ) )
            return 1000;
        int d = (int) ( se_of( a ) & 0x7fff ) - (int) ( se_of( b ) & 0x7fff );
        if ( d != 1 && d != -1 )
            return 1000;
        const x80 & hi = ( d > 0 ) ? a : b;
        const x80 & lo = ( d > 0 ) ? b : a;
        // 2 * hi - lo, with hi near 2^63 and lo near 2^64
        uint64_t above = sig_of( hi ) - 0x8000000000000000ull;
        uint64_t below = 0xffffffffffffffffull - sig_of( lo );
        if ( above > 500 || below > 500 )
            return 1000;
        return (int64_t) ( 2 * above + below + 1 );
    }
    uint64_t x = sig_of( a ), y = sig_of( b );
    uint64_t diff = x > y ? x - y : y - x;
    return diff > 1000 ? 1000 : (int64_t) diff;
}

static void check_close( const char * name, const x80 & got, const x80 & expected )
{
    int64_t u = ulps( got, expected );
    if ( verbose )
        printf( "  raw %-20s %04x %016llx  expected %04x %016llx  ulps %lld\n", name, se_of( got ), (unsigned long long) sig_of( got ),
                se_of( expected ), (unsigned long long) sig_of( expected ), (long long) u );
    bool ok = ( u <= 2 );
    printf( "%-26s %s\n", name, ok ? "ok" : "too far" );
    if ( !ok )
        errors++;
}

// For these inputs, up is 1 when the correctly rounded magnitude is above the exact magnitude, 0 when below,
// and -1 for F2XM1(+1) and F2XM1(-1), where Intel sets PE and clears C1 despite the exact values.
// A result one ulp from the expected value on the exact result's side is its other neighbor, so its C1 is the
// opposite; results further away aren't checked. Nothing is printed when the status is right, so the transcript stays
// comparable with hardware.

static bool larger_magnitude( const x80 & a, const x80 & b )
{
    uint16_t ea = se_of( a ) & 0x7fff, eb = se_of( b ) & 0x7fff;
    return ( ea != eb ) ? ( ea > eb ) : ( sig_of( a ) > sig_of( b ) );
}

static void check_status( const char * name, const x80 & got, const x80 & expected, int up, uint16_t sw )
{
    int c1 = ( sw >> 9 ) & 1, pe = ( sw >> 5 ) & 1;
    bool ok = true;
    if ( up < 0 )
        ok = ( 0x020 == ( sw & 0x23f ) && 0 == ulps( got, expected ) );
    else if ( 0 == ulps( got, expected ) )
        ok = ( pe && c1 == up );
    else if ( 1 == ulps( got, expected ) && larger_magnitude( got, expected ) == !up )
        ok = ( pe && c1 == !up );
    if ( !ok )
    {
        printf( "%-26s status wrong: c1 %d pe %d\n", name, c1, pe );
        errors++;
    }
}

static void test_f2xm1_fyl2xp1()
{
    struct { const char * name; x80 x, expected; int up; } f2[] = {
        { "f2xm1 2^-33", X( 0x3fde, 0x8000000000000000ull ), X( 0x3fdd, 0xb17217f7f08f37abull ), 0 },
        { "f2xm1 -2^-60", X( 0xbfc3, 0x8000000000000000ull ), X( 0xbfc2, 0xb17217f7d1cf79a8ull ), 1 },
        { "f2xm1 0.1", X( 0x3ffb, 0xcccccccccccccccdull ), X( 0x3ffb, 0x92fdf71283321315ull ), 0 },
        { "f2xm1 -0.5", X( 0xbffe, 0x8000000000000000ull ), X( 0xbffd, 0x95f619980c4336f7ull ), 0 },
        { "f2xm1 0.75", X( 0x3ffe, 0xc000000000000000ull ), X( 0x3ffe, 0xae89f995ad3ad5e8ull ), 0 },
        { "f2xm1 1", one, one, -1 },
        { "f2xm1 -1", X( 0xbfff, 0x8000000000000000ull ), X( 0xbffe, 0x8000000000000000ull ), -1 },
    };
    for ( size_t i = 0; i < sizeof( f2 ) / sizeof( f2[ 0 ] ); i++ )
    {
        x80 r;
        uint16_t sw;
        __asm__ volatile( "fninit\n fldt %2\n f2xm1\n fnstsw %%ax\n fstpt %0\n fninit\n" : "=m"( r ), "=&a"( sw ) : "m"( f2[ i ].x ) : X87_CLOBBERS );
        check_close( f2[ i ].name, r, f2[ i ].expected );
        check_status( f2[ i ].name, r, f2[ i ].expected, f2[ i ].up, sw );
    }

    struct { const char * name; x80 x, y, expected; int up; } fy[] = {
        { "fyl2xp1 2^-50, 1", X( 0x3fcd, 0x8000000000000000ull ), one, X( 0x3fcd, 0xb8aa3b295c17d9a6ull ), 0 },
        { "fyl2xp1 -2^-40, 3", X( 0xbfd7, 0x8000000000000000ull ), three, X( 0xbfd9, 0x8a7fac5f05573463ull ), 1 },
        { "fyl2xp1 0.1, 1", X( 0x3ffb, 0xcccccccccccccccdull ), one, X( 0x3ffc, 0x8ccdb9465ce83fffull ), 0 },
        { "fyl2xp1 -0.25, 1", X( 0xbffd, 0x8000000000000000ull ), one, X( 0xbffd, 0xd47fcb8c0852f0c1ull ), 1 },
        { "fyl2xp1 0.28, -2", X( 0x3ffd, 0x8f5c28f5c28f5c29ull ), X( 0xc000, 0x8000000000000000ull ), X( 0xbffe, 0xb6587b432e47501bull ), 0 },
    };
    for ( size_t i = 0; i < sizeof( fy ) / sizeof( fy[ 0 ] ); i++ )
    {
        x80 r;
        uint16_t sw;
        __asm__ volatile( "fninit\n fldt %3\n fldt %2\n fyl2xp1\n fnstsw %%ax\n fstpt %0\n fninit\n" : "=m"( r ), "=&a"( sw ) : "m"( fy[ i ].x ), "m"( fy[ i ].y ) : X87_CLOBBERS );
        check_close( fy[ i ].name, r, fy[ i ].expected );
        check_status( fy[ i ].name, r, fy[ i ].expected, fy[ i ].up, sw );
    }

    // Outside the defined range |x| < 1 - sqrt(2)/2 Intel documents no result, but an accurate y * log2(1 + x) is
    // what programs expect. Only the values are checked; the last three are exact.
    struct { const char * name; x80 x, y, expected; } fyo[] = {
        { "fyl2xp1 0.4, 1", X( 0x3ffd, 0xcccccccccccccccdull ), one, X( 0x3ffd, 0xf889dd76982ede74ull ) },
        { "fyl2xp1 -0.9, 1", X( 0xbffe, 0xe666666666666666ull ), one, X( 0xc000, 0xd49a784bcd1b8afdull ) },
        { "fyl2xp1 3.5, 1", X( 0x4000, 0xe000000000000000ull ), one, X( 0x4000, 0x8ae00d1cfdeb43d0ull ) },
        { "fyl2xp1 1e10, 1", X( 0x4020, 0x9502f90000000000ull ), one, X( 0x4004, 0x84e08b2f62abb7e4ull ) },
        { "fyl2xp1 2^100.5, 0.5", X( 0x4063, 0xb504f333f9de6484ull ), X( 0x3ffe, 0x8000000000000000ull ), X( 0x4004, 0xc900000000000000ull ) },
        { "fyl2xp1 1, -2", one, X( 0xc000, 0x8000000000000000ull ), X( 0xc000, 0x8000000000000000ull ) },
        { "fyl2xp1 -0.75, 3", X( 0xbffe, 0xc000000000000000ull ), three, X( 0xc001, 0xc000000000000000ull ) },
        { "fyl2xp1 -1+2^-64, 1", X( 0xbffe, 0xffffffffffffffffull ), one, X( 0xc005, 0x8000000000000000ull ) },
    };
    for ( size_t i = 0; i < sizeof( fyo ) / sizeof( fyo[ 0 ] ); i++ )
    {
        x80 r;
        __asm__ volatile( "fninit\n fldt %2\n fldt %1\n fyl2xp1\n fstpt %0\n fninit\n" : "=m"( r ) : "m"( fyo[ i ].x ), "m"( fyo[ i ].y ) : X87_CLOBBERS );
        check_close( fyo[ i ].name, r, fyo[ i ].expected );
    }

    // exact cases
    x80 r;
    const x80 zeros[] = { pos_zero, neg_zero };
    for ( const x80 & z : zeros )
    {
        uint16_t sw;
        __asm__ volatile( "fninit\n fldt %2\n f2xm1\n fnstsw %%ax\n fstpt %0\n fninit\n" : "=m"( r ), "=&a"( sw ) : "m"( z ) : X87_CLOBBERS );
        if ( ( sw & 0x23f ) || 0 != ulps( r, z ) )
        {
            printf( "f2xm1 signed zero failed: input %04x status %03x\n", se_of( z ), sw & 0x23f );
            errors++;
        }
    }
    px( "f2xm1 -0", r );
    __asm__ volatile( "fninit\n fldt %2\n fldt %1\n fyl2xp1\n fstpt %0\n fninit\n" : "=m"( r ) : "m"( neg_zero ), "m"( three ) : X87_CLOBBERS );
    px( "fyl2xp1 -0, 3", r );
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

// fsin, fcos, fsincos, and fptan reduce the argument by the 66-bit approximation of pi that the Intel manual
// describes, so near multiples of pi/2 and for large arguments the results aren't the true functions: sin(fldpi)
// is -2^-64. The expected values are the correctly rounded results of that reduction, computed with 500 decimal
// digits; Rosetta 2 is within 1 ulp of all of them. The old emulation was accurate only to about double precision.

static void test_trig_accuracy()
{
    struct { x80 x, s, c, t; } cases[] = {
        { X( 0x3ffe, 0x8000000000000000ull ), X( 0x3ffd, 0xf57743a2582f7f44ull ), X( 0x3ffe, 0xe0a94032dbea7ceeull ), X( 0x3ffe, 0x8bda7adf9a3a5219ull ) },
        { X( 0xc002, 0xc000000000000000ull ), X( 0x3ffe, 0x895cd7bebb2d2a4eull ), X( 0x3ffe, 0xd806d0235b2f15a0ull ), X( 0x3ffe, 0xa2c7b75e7039d6d2ull ) },
        { X( 0x4000, 0xc90fdaa22168c235ull ), X( 0xbfbf, 0x8000000000000000ull ), X( 0xbfff, 0x8000000000000000ull ), X( 0x3fbf, 0x8000000000000000ull ) },
        { X( 0x3fff, 0xc90fdaa22168c235ull ), X( 0x3fff, 0x8000000000000000ull ), X( 0xbfbe, 0x8000000000000000ull ), X( 0xc040, 0x8000000000000000ull ) },
        { X( 0x4001, 0xc90fdaa22168c235ull ), X( 0x3fc0, 0x8000000000000000ull ), X( 0x3fff, 0x8000000000000000ull ), X( 0x3fc0, 0x8000000000000000ull ) },
        { X( 0x4020, 0x9502f90000000000ull ), X( 0xbffd, 0xf99a63c49c6f2b1aull ), X( 0x3ffe, 0xdf84c480eb7f65b5ull ), X( 0xbffe, 0x8ef0007a0f690aa4ull ) },
        { X( 0xc00c, 0xc0e6b7318fc50481ull ), X( 0x3ffe, 0xb414c50e76a9381bull ), X( 0x3ffe, 0xb5f3e44ff1b70e45ull ), X( 0x3ffe, 0xfd5de5142f0fffd2ull ) },
        { X( 0x403a, 0xde0b6b3a76400000ull ), X( 0xbffe, 0xfe293239d98b5dc4ull ), X( 0x3ffb, 0xf50b31631bcfd88cull ), X( 0xc002, 0x84c32e183a850c22ull ) },
        { X( 0x403d, 0x8000000000000000ull ), X( 0xbffe, 0xb506a9dd559cf157ull ), X( 0xbffe, 0xb5033c867715345aull ), X( 0x3fff, 0x80026c6541a088b0ull ) },
        { X( 0x403d, 0xffffffffffffffffull ), X( 0x3ffe, 0xe0ab9300da6d2684ull ), X( 0x3ffd, 0xf56ec1e0a37c4176ull ), X( 0x3fff, 0xea57f75b8bfebb70ull ) },
        { X( 0x3fc5, 0xa000000000000000ull ), X( 0x3fc5, 0xa000000000000000ull ), X( 0x3fff, 0x8000000000000000ull ), X( 0x3fc5, 0xa000000000000000ull ) },
        { X( 0x4026, 0xb6540af38a861055ull ), X( 0x3fe5, 0xe1712c4ee1fff8b7ull ), X( 0xbffe, 0xffffffffffffe72full ), X( 0xbfe5, 0xe1712c4ee2000e92ull ) },
        { X( 0x4012, 0xb7ef90acef8bbfa2ull ), X( 0xbfd4, 0x82afec0000000000ull ), X( 0xbfff, 0x8000000000000000ull ), X( 0x3fd4, 0x82afec0000000000ull ) },
        { X( 0x403b, 0xe9338aae4c0c703bull ), X( 0x3ffe, 0xfac9faa8e53061a9ull ), X( 0x3ffc, 0xcd8ee92296562b73ull ), X( 0x4001, 0x9c2a390f523a61f7ull ) },
    };
    for ( size_t i = 0; i < sizeof( cases ) / sizeof( cases[ 0 ] ); i++ )
    {
        x80 s, c, t, s2, c2;
        __asm__ volatile( "fninit\n fldt %5\n fsin\n fstpt %0\n fldt %5\n fcos\n fstpt %1\n fldt %5\n fptan\n fstp %%st(0)\n fstpt %2\n"
                          "fldt %5\n fsincos\n fstpt %4\n fstpt %3\n fninit\n"
                          : "=m"( s ), "=m"( c ), "=m"( t ), "=m"( s2 ), "=m"( c2 ) : "m"( cases[ i ].x ) : X87_CLOBBERS );
        char name[ 60 ];
        snprintf( name, sizeof( name ), "fsin %04x %016llx", se_of( cases[ i ].x ), (unsigned long long) sig_of( cases[ i ].x ) );
        check_close( name, s, cases[ i ].s );
        name[ 1 ] = 'c'; name[ 2 ] = 'o'; name[ 3 ] = 's';
        check_close( name, c, cases[ i ].c );
        check_close( "  fptan", t, cases[ i ].t );
        check_close( "  fsincos sin", s2, cases[ i ].s );
        check_close( "  fsincos cos", c2, cases[ i ].c );
    }
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

struct env28 { uint32_t cw, sw, tw, ip, cs_op, dp, ds; };
struct env14 { uint16_t cw, sw, tw, ip, cs_op, dp, ds; };

static void test_env()
{
    // tags: st(0) valid, st(1) zero, st(2) special (denormal), st(3) special (inf), st(4) empty (freed), st(5) valid
    env28 e;
    uint16_t cw_after;
    __asm__ volatile( "fninit\n fld1\n fldt %2\n fldt %3\n fldz\n fldt %4\n fld1\n ffree %%st(4)\n fnstenv %0\n fnstcw %1\n fninit\n"
                      : "=m"( e ), "=m"( cw_after ) : "m"( one ), "m"( pos_inf ), "m"( denormal ) : X87_CLOBBERS );
    printf( "%-26s cw %04x sw %04x tw %04x top %u cw after %04x\n", "fnstenv", e.cw & 0xffff, e.sw & 0xffff, e.tw & 0xffff,
            ( e.sw >> 11 ) & 7, cw_after );

    // fnstenv masks every exception after storing
    uint16_t cw_unmasked = 0x0b60, cw2;
    __asm__ volatile( "fninit\n fldcw %2\n fnstenv %0\n fnstcw %1\n fninit\n" : "=m"( e ), "=m"( cw2 ) : "m"( cw_unmasked ) : X87_CLOBBERS );
    printf( "%-26s cw %04x cw after %04x\n", "fnstenv unmasked", e.cw & 0xffff, cw2 );

    // fldenv restores control, status with top, and tags. mark st(0) empty and change rounding to down
    __asm__ volatile( "fninit\n fld1\n fldpi\n fnstenv %0\n fninit\n" : "=m"( e ) : : X87_CLOBBERS );
    uint32_t top = ( e.sw >> 11 ) & 7;
    e.tw |= 3u << ( 2 * top );
    e.cw = ( e.cw & ~0xc00u ) | 0x400;
    uint16_t sw_fxam, cw3, sw3;
    x80 st1;
    // fldenv doesn't load registers, so reload them first with fld/ffree then restore the environment over them
    __asm__ volatile( "fninit\n fld1\n fldpi\n fldenv %4\n fxam\n fnstsw %%ax\n fnstcw %1\n fnstsw %2\n fincstp\n fstpt %3\n fninit\n"
                      : "=&a"( sw_fxam ), "=m"( cw3 ), "=m"( sw3 ), "=m"( st1 ) : "m"( e ) : X87_CLOBBERS );
    psw( "fldenv st(0) empty fxam", sw_fxam & 0x4500 );
    printf( "%-26s cw %04x top %u\n", "fldenv", cw3, ( sw3 >> 11 ) & 7 );
    px( "fldenv st(1)", st1 );

    // the 16-bit form: 14 bytes
    uint8_t buf[ 32 ];
    memset( buf, 0xaa, sizeof( buf ) );
    __asm__ volatile( "fninit\n fld1\n fldz\n .byte 0x66\n fnstenv %0\n fninit\n" : "=m"( buf ) : : X87_CLOBBERS );
    env14 e14;
    memcpy( &e14, buf, sizeof( e14 ) );
    printf( "%-26s cw %04x sw %04x tw %04x byte 14 %02x\n", "fnstenv 16-bit", e14.cw, e14.sw, e14.tw, buf[ 14 ] );
    e14.cw = 0x0f7f;
    memcpy( buf, &e14, sizeof( e14 ) );
    uint16_t cw4, sw4;
    __asm__ volatile( "fninit\n .byte 0x66\n fldenv %2\n fnstcw %0\n fnstsw %1\n fninit\n" : "=m"( cw4 ), "=m"( sw4 ) : "m"( buf ) : X87_CLOBBERS );
    printf( "%-26s cw %04x top %u\n", "fldenv 16-bit", cw4, ( sw4 >> 11 ) & 7 );
}

static void test_save()
{
    uint8_t s[ 108 ];
    uint16_t cw_after, cw_down = 0x077f;
    env28 e_after;
    __asm__ volatile( "fninit\n fld1\n fldpi\n fldz\n fldcw %3\n fnsave %0\n fnstcw %1\n fnstenv %2\n fninit\n"
                      : "=m"( s ), "=m"( cw_after ), "=m"( e_after ) : "m"( cw_down ) : X87_CLOBBERS );
    env28 e;
    memcpy( &e, s, sizeof( e ) );
    printf( "%-26s cw %04x top %u tw %04x\n", "fnsave", e.cw & 0xffff, ( e.sw >> 11 ) & 7, e.tw & 0xffff );
    for ( int i = 0; i < 3; i++ )
    {
        x80 v;
        memcpy( &v, s + 28 + 10 * i, 10 );
        char name[ 30 ];
        snprintf( name, sizeof( name ), "fnsave st(%d)", i );
        px( name, v );
    }
    printf( "%-26s cw %04x sw %04x tw %04x\n", "after fnsave", cw_after, e_after.sw & 0xffff, e_after.tw & 0xffff );

    // frstor puts them back in stack order. change st(1) from pi to 2 first
    memcpy( s + 38, &two, 10 );
    x80 r0, r1, r2;
    uint16_t cw5;
    __asm__ volatile( "fninit\n frstor %4\n fnstcw %3\n fstpt %0\n fstpt %1\n fstpt %2\n fninit\n"
                      : "=m"( r0 ), "=m"( r1 ), "=m"( r2 ), "=m"( cw5 ) : "m"( s ) : X87_CLOBBERS );
    px( "frstor st(0)", r0 );
    px( "frstor st(1)", r1 );
    px( "frstor st(2)", r2 );
    printf( "%-26s cw %04x\n", "frstor", cw5 );

    // the 16-bit form: 94 bytes with the registers at 14
    uint8_t s16[ 100 ];
    memset( s16, 0xaa, sizeof( s16 ) );
    __asm__ volatile( "fninit\n fld1\n fldl2e\n .byte 0x66\n fnsave %0\n fninit\n" : "=m"( s16 ) : : X87_CLOBBERS );
    env14 e14;
    memcpy( &e14, s16, sizeof( e14 ) );
    x80 v0, v1;
    memcpy( &v0, s16 + 14, 10 );
    memcpy( &v1, s16 + 24, 10 );
    printf( "%-26s cw %04x top %u tw %04x byte 94 %02x\n", "fnsave 16-bit", e14.cw, ( e14.sw >> 11 ) & 7, e14.tw, s16[ 94 ] );
    px( "fnsave 16-bit st(0)", v0 );
    px( "fnsave 16-bit st(1)", v1 );
    __asm__ volatile( "fninit\n .byte 0x66\n frstor %2\n fstpt %0\n fstpt %1\n fninit\n" : "=m"( r0 ), "=m"( r1 ) : "m"( s16 ) : X87_CLOBBERS );
    px( "frstor 16-bit st(0)", r0 );
    px( "frstor 16-bit st(1)", r1 );
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

static void test_fxsave()
{
    static uint8_t area[ 512 ] __attribute__( ( aligned( 16 ) ) );
    static uint8_t pattern[ 16 ] __attribute__( ( aligned( 16 ) ) ) = { 0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe,
                                                                          0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef };
    static uint8_t saved_xmm1[ 16 ] __attribute__( ( aligned( 16 ) ) );
    memset( area, 0x5a, sizeof( area ) );

    // xmm1 is saved and restored inside the asm, so it needs no clobber, which 32-bit builds without sse can't name
    __asm__ volatile( "movups %%xmm1, %1\n movups %2, %%xmm1\n"
                      "fninit\n fld1\n fldpi\n fldz\n ffree %%st(1)\n fxsave %0\n"
                      "movups %1, %%xmm1\n fninit\n"
                      : "=m"( area ), "+m"( saved_xmm1 ) : "m"( pattern ) : X87_CLOBBERS );

    uint16_t fcw, fsw;
    uint32_t mxcsr;
    memcpy( &fcw, area + 0, 2 );
    memcpy( &fsw, area + 2, 2 );
    memcpy( &mxcsr, area + 24, 4 );
    printf( "%-26s fcw %04x fsw %04x ftw %02x mxcsr %04x\n", "fxsave", fcw, fsw, area[ 4 ], mxcsr & 0x7f80 ); // masks and rounding. -ffast-math sets ftz and daz
    for ( int i = 0; i < 3; i++ )
    {
        x80 v;
        memcpy( &v, area + 32 + 16 * i, 10 );
        char name[ 30 ];
        snprintf( name, sizeof( name ), "fxsave st(%d)", i );
        px( name, v );
    }
    printf( "%-26s", "fxsave xmm1" );
    for ( int i = 15; i >= 0; i-- )
        printf( "%02x", area[ 160 + 16 + i ] );
    printf( "\n%-26s %s\n", "fxsave area 464", ( 0x5a == area[ 464 ] ) ? "untouched" : "written" );

    // fxrstor: new st(0), rounding down in mxcsr and the x87 control word, and xmm1
    x80 seven_v = seven;
    memcpy( area + 32, &seven_v, 10 );
    uint32_t new_mxcsr = ( mxcsr & ~0x6000u ) | 0x2000; // round down
    memcpy( area + 24, &new_mxcsr, 4 );
    uint16_t new_fcw = ( fcw & ~0xc00 ) | 0x400;
    memcpy( area + 0, &new_fcw, 2 );
    for ( int i = 0; i < 16; i++ )
        area[ 160 + 16 + i ] = (uint8_t) ( 0xa0 + i );

    // st(1) was freed before fxsave, so it's empty after fxrstor: skip it with fincstp rather than pop it
    static uint8_t xmm1_after[ 16 ] __attribute__( ( aligned( 16 ) ) );
    x80 r0, r2;
    uint32_t mxcsr_after, mxcsr_saved;
    uint16_t fcw_after, sw_e;
    __asm__ volatile( "stmxcsr %6\n movups %%xmm1, %5\n"
                      "fninit\n fxrstor %8\n fnstcw %2\n stmxcsr %3\n movups %%xmm1, %4\n"
                      "fstpt %0\n fxam\n fnstsw %%ax\n fincstp\n fstpt %1\n"
                      "movups %5, %%xmm1\n ldmxcsr %6\n fninit\n"
                      : "=m"( r0 ), "=m"( r2 ), "=m"( fcw_after ), "=m"( mxcsr_after ), "=m"( xmm1_after ),
                        "+m"( saved_xmm1 ), "=m"( mxcsr_saved ), "=&a"( sw_e )
                      : "m"( area ) : X87_CLOBBERS XMM_CLOBBERS );
    px( "fxrstor st(0)", r0 );
    px( "fxrstor st(2)", r2 );
    psw( "fxrstor st(1) fxam", sw_e & 0x4500 );
    printf( "%-26s fcw %04x mxcsr rc %u\n", "fxrstor", fcw_after, ( mxcsr_after >> 13 ) & 3 );
    printf( "%-26s", "fxrstor xmm1" );
    for ( int i = 15; i >= 0; i-- )
        printf( "%02x", xmm1_after[ i ] );
    printf( "\n" );
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

static void test_free()
{
    // ffree st(1) leaves the top alone
    env28 e;
    __asm__ volatile( "fninit\n fld1\n fldpi\n ffree %%st(1)\n fnstenv %0\n fninit\n" : "=m"( e ) : : X87_CLOBBERS );
    printf( "%-26s tw %04x top %u\n", "ffree st(1)", e.tw & 0xffff, ( e.sw >> 11 ) & 7 );

    // fxch swaps tags too: exchange an empty st(1) with a valid st(0)
    uint16_t sw0;
    __asm__ volatile( "fninit\n fld1\n fldpi\n ffree %%st(1)\n fxch %%st(1)\n fxam\n fnstsw %%ax\n fninit\n" : "=&a"( sw0 ) : : X87_CLOBBERS );
    psw( "fxch empty to st(0) fxam", sw0 & 0x4500 );
}

// ffreep, the undocumented aliases, and fsetpm run on Intel and AMD CPUs, but Rosetta 2 faults on them

static void test_aliases()
{
    x80 r0, r1;
    uint16_t sw;

    // ffreep st(0): frees and pops, leaving 1 on top
    __asm__ volatile( "fninit\n fld1\n fldpi\n .byte 0xdf, 0xc0\n fnstsw %%ax\n fstpt %0\n fninit\n" : "=m"( r0 ), "=&a"( sw ) : : X87_CLOBBERS );
    px( "ffreep st(0)", r0 );
    printf( "%-26s top %u\n", "", ( sw >> 11 ) & 7 );

    // fstp1 st(1): d9 d9. stores st(0) in st(1) and pops
    __asm__ volatile( "fninit\n fld1\n fldpi\n .byte 0xd9, 0xd9\n fnstsw %%ax\n fstpt %0\n fninit\n" : "=m"( r0 ), "=&a"( sw ) : : X87_CLOBBERS );
    px( "fstp1 st(1)", r0 );
    printf( "%-26s top %u\n", "", ( sw >> 11 ) & 7 );

    // fstp8 st(1): df d1 and fstp9 st(1): df d9
    __asm__ volatile( "fninit\n fld1\n fldl2e\n .byte 0xdf, 0xd1\n fstpt %0\n fninit\n" : "=m"( r0 ) : : X87_CLOBBERS );
    px( "fstp8 st(1)", r0 );
    __asm__ volatile( "fninit\n fld1\n fldln2\n .byte 0xdf, 0xd9\n fstpt %0\n fninit\n" : "=m"( r0 ) : : X87_CLOBBERS );
    px( "fstp9 st(1)", r0 );

    // fxch4 st(1): dd c9 and fxch7 st(1): df c9
    __asm__ volatile( "fninit\n fld1\n fldpi\n .byte 0xdd, 0xc9\n fstpt %0\n fstpt %1\n fninit\n" : "=m"( r0 ), "=m"( r1 ) : : X87_CLOBBERS );
    px( "fxch4 st(0)", r0 );
    px( "fxch4 st(1)", r1 );
    __asm__ volatile( "fninit\n fld1\n fldz\n .byte 0xdf, 0xc9\n fstpt %0\n fstpt %1\n fninit\n" : "=m"( r0 ), "=m"( r1 ) : : X87_CLOBBERS );
    px( "fxch7 st(0)", r0 );
    px( "fxch7 st(1)", r1 );

    // fcom2 st(1): dc d1. fcomp3 st(1): dc d9. fcomp5 st(1): de d1. compare 1 with pi
    uint16_t s1, s2, s3, t2, t3;
    __asm__ volatile( "fninit\n fldpi\n fld1\n .byte 0xdc, 0xd1\n fnstsw %%ax\n fninit\n" : "=&a"( s1 ) : : X87_CLOBBERS );
    __asm__ volatile( "fninit\n fldpi\n fld1\n .byte 0xdc, 0xd9\n fnstsw %%ax\n fninit\n" : "=&a"( s2 ) : : X87_CLOBBERS );
    __asm__ volatile( "fninit\n fldpi\n fld1\n .byte 0xde, 0xd1\n fnstsw %%ax\n fninit\n" : "=&a"( s3 ) : : X87_CLOBBERS );
    __asm__ volatile( "fninit\n fldpi\n fldpi\n .byte 0xdc, 0xd9\n fnstsw %%ax\n fninit\n" : "=&a"( t2 ) : : X87_CLOBBERS );
    __asm__ volatile( "fninit\n fld1\n fldpi\n .byte 0xde, 0xd1\n fnstsw %%ax\n fninit\n" : "=&a"( t3 ) : : X87_CLOBBERS );
    psw( "fcom2 1, pi", s1 & 0x4500 );
    printf( "%-26s top %u\n", "", ( s1 >> 11 ) & 7 );
    psw( "fcomp3 1, pi", s2 & 0x4500 );
    printf( "%-26s top %u\n", "", ( s2 >> 11 ) & 7 );
    psw( "fcomp5 1, pi", s3 & 0x4500 );
    printf( "%-26s top %u\n", "", ( s3 >> 11 ) & 7 );
    psw( "fcomp3 pi, pi", t2 & 0x4500 );
    psw( "fcomp5 pi, 1", t3 & 0x4500 );

    // feni, fdisi, and fsetpm are ignored
    uint16_t cw0, cw1, sw1;
    __asm__ volatile( "fninit\n fld1\n fnstcw %0\n .byte 0xdb, 0xe0\n .byte 0xdb, 0xe1\n .byte 0xdb, 0xe4\n fnstcw %1\n fnstsw %2\n fstpt %3\n fninit\n"
                      : "=m"( cw0 ), "=m"( cw1 ), "=m"( sw1 ), "=m"( r0 ) : : X87_CLOBBERS );
    printf( "%-26s cw %04x %04x sw %04x\n", "feni fdisi fsetpm", cw0, cw1, sw1 );
    px( "", r0 );
}

//////////////////////////////////////////////////////////////////////////////////////////////////////

static void test_fbstp()
{
    struct { const char * name; x80 v; uint16_t cw; } cases[] = {
        { "123456789012345678", X( 0x4037, 0xdb4da5d31879a700ull ), 0x037f },
        { "-2.5 nearest", X( 0xc000, 0xa000000000000000ull ), 0x037f },
        { "-2.5 up", X( 0xc000, 0xa000000000000000ull ), 0x0b7f },
        { "-0", neg_zero, 0x037f },
        { "1e18", X( 0x403a, 0xde0b6b3a76400000ull ), 0x037f },
        { "qnan", qnan, 0x037f },
    };
    for ( size_t i = 0; i < sizeof( cases ) / sizeof( cases[ 0 ] ); i++ )
    {
        uint8_t bcd[ 10 ];
        uint16_t sw;
        __asm__ volatile( "fninit\n fldcw %3\n fldt %2\n fbstp %0\n fnstsw %%ax\n fninit\n"
                          : "=m"( bcd ), "=&a"( sw ) : "m"( cases[ i ].v ), "m"( cases[ i ].cw ) : X87_CLOBBERS );
        printf( "%-26s ", cases[ i ].name );
        for ( int b = 9; b >= 0; b-- )
            printf( "%02x", bcd[ b ] );
        printf( "  exceptions %02x\n", sw & 0x21 );
    }
}

int main( int argc, char * argv[] )
{
    verbose = ( argc > 1 );
    if ( verbose )
        setvbuf( stdout, 0, _IONBF, 0 );
    test_constants();
    test_prem();
    test_fxam();
    test_fxtract();
    test_fscale();
    test_trig_range();
    test_f2xm1_fyl2xp1();
    test_trig_accuracy();
    test_env();
    test_save();
    test_fxsave();
    test_free();
#if !defined( __APPLE__ )
    test_aliases();
#endif
    test_fbstp();

    printf( "tx87ops %s\n", errors ? "failed" : "completed with great success" );
    return errors ? 1 : 0;
}
