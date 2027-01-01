/*
    Differential tester for the x64/x32 instruction loops. tests/test_fast_tier.py drives it.

    Build this file twice: with -DNDEBUG (the fast tier) and with -DNDEBUG -DX64_NO_FAST_TIER (only the original switch).
        fuzz dump file count seed [ints]    write random programs and their starting registers. "ints" omits SSE
        fuzz play file                      run them, printing one hash per program of registers, flags, rip,
                                            instruction count, and memory
        fuzz play file N                    run only program N, and print its bytes and final registers
        fuzz play file x                    hash only the XMM registers
    Both builds must print the same hashes. Programs alternate between x64 and x32 mode.

    Programs are saved to a file instead of being regenerated because C++ leaves argument evaluation order, and so the
    sequence of random numbers, up to the compiler. That also allows the same file to be played on big-endian hosts:
    cross-compile with -DTARGET_BIG_ENDIAN and run under m68 or sparcos. On m68, a few floating-point results differ from
    other hosts because of its soft-float library, but its two builds must still match each other.
*/
#include "x64.cxx"
#include <vector>
#include <random>
#include <string>
CDJLTrace tracer;
void emulator_invoke_svc( x64 &cpu ) { cpu.end_emulation(); }
const char *emulator_symbol_lookup( uint64_t, uint64_t &o )
{
    o = 0;
    return "";
}
const char *emulator_symbol_lookup( uint32_t, uint32_t &o )
{
    o = 0;
    return "";
}
void emulator_hard_termination( x64 &cpu, const char *p, uint64_t v )
{
    printf( "HARD %s %llx\n", p, (unsigned long long)v );
    exit( 1 );
}
static mt19937_64 rng;
static uint64_t guest64( uint64_t w )
{
#ifdef TARGET_BIG_ENDIAN
    return flip_endian64( w );
#else
    return w;
#endif
}
static uint32_t rnd( uint32_t n ) { return (uint32_t)( rng() % n ); }
// integer register values, biased toward boundary cases
static uint64_t edge()
{
    static const uint64_t e[] = { 0,
                                  1,
                                  2,
                                  0x7f,
                                  0x80,
                                  0xff,
                                  0x7fff,
                                  0x8000,
                                  0xffff,
                                  0x7fffffff,
                                  0x80000000,
                                  0xffffffff,
                                  0x7fffffffffffffff,
                                  0x8000000000000000,
                                  ~0ull,
                                  0xf,
                                  0x10 };
    switch ( rnd( 4 ) )
    {
    case 0:
        return e[rnd( 17 )];
    case 1:
        return rnd( 256 );
    case 2:
        return rng() & 0xffffffff;
    default:
        return rng();
    }
}
// XMM lanes: zeros, infinities, NaNs, ordinary values, and noise
static uint64_t xedge()
{
    double d;
    uint64_t u;
    float f[2];
    switch ( rnd( 8 ) )
    {
    case 0:
        return 0;
    case 1:
        return 0x8000000000000000;
    case 2:
        return 0x7ff0000000000000;
    case 3:
        return 0x7ff8000000000000;
    case 4:
        return 0xfff8000000000001;
    case 5:
        f[0] = (float)( (int)rnd( 2000 ) - 1000 ) / 7;
        f[1] = rnd( 3 ) ? INFINITY : -0.0f;
        memcpy( &u, f, 8 );
        return u;
    case 6:
        d = ( (int)rnd( 20000 ) - 10000 ) / 3.0;
        memcpy( &u, &d, 8 );
        return u;
    default:
        return rng();
    }
}
const uint64_t guest_base = 0x400000, guest_size = 0x40000;
static vector<uint8_t> code;
static bool mode32;
static void emit( uint32_t x ) { code.push_back( (uint8_t)x ); }
static void emit_n( uint64_t v, int n )
{
    for ( int i = 0; i < n; i++ )
        emit( (uint32_t)( v >> ( 8 * i ) ) );
}
static void movimm( int r, uint64_t v )
{
    if ( !mode32 )
        emit( 0x48 | ( r >> 3 ) );
    emit( 0xb8 | ( r & 7 ) );
    emit_n( v, mode32 ? 4 : 8 );
}
static uint64_t ptr() { return guest_base + 0x10000 + rnd( 0x10000 ); }
// Emit prefix + REX + opcode + modrm + immediate, after loading address registers so that memory operands land in guest RAM.
// regf: modrm reg field, or -1 for random. mode: 0 any operand, 1 register only, 2 memory only. immn: immediate bytes.
// rexw: 1 forces REX.W, 0 forbids it, -1 leaves it random.
static void ins( int pfx, vector<int> op, int regf, int mode, int immn, int rexw = -1 )
{
    int rex = mode32 ? 0 : rnd( 2 ) ? 0x40 | rnd( 16 ) : 0;
    if ( rexw == 1 && !mode32 )
        rex = ( rex ? rex : 0x40 ) | 8;
    if ( rexw == 0 )
        rex &= ~8;
    if ( regf >= 0 )
        rex &= ~4;
    int reg = regf >= 0 ? regf : rnd( 8 );
    int mod = mode == 1 ? 3 : mode == 2 ? rnd( 3 ) : rnd( 2 ) ? 3 : rnd( 3 );
    int rm = rnd( 8 );
    vector<uint8_t> tail;
    int base = -1, idx = -1;
    int64_t disp = 0;
    int dn = 0;
    int sib = -1;
    uint64_t tgt = ptr();
    if ( mod != 3 )
    {
        if ( rm == 4 )
        {
            int s = rnd( 4 ), i = rnd( 8 ), bs = rnd( 8 );
            sib = s << 6 | i << 3 | bs;
            int ix = i | ( ( rex & 2 ) << 2 );
            int bx = bs | ( ( rex & 1 ) << 3 );
            uint64_t iv = ix == 4 ? 0 : rnd( 64 );
            if ( ix != 4 )
                idx = ix;
            if ( mod == 0 && bs == 5 )
            {
                dn = 4;
                disp = (int64_t)( tgt - ( iv << s ) );
                if ( ix != 4 )
                    movimm( ix, iv );
            }
            else
            {
                dn = mod == 0 ? 0 : mod == 1 ? 1 : 4;
                disp = dn == 0 ? 0 : dn == 1 ? (int8_t)rnd( 256 ) : (int)rnd( 4096 ) - 2048;
                if ( ix != 4 && ix == bx )
                {
                    uint64_t v = tgt / ( ( 1ull << s ) + 1 );
                    movimm( ix, v );
                }
                else
                {
                    if ( ix != 4 )
                        movimm( ix, iv );
                    movimm( bx, tgt );
                }
                base = bx;
            }
        }
        else if ( mod == 0 && rm == 5 )
        {
            dn = 4;
            disp = tgt;
        }
        else
        {
            base = rm | ( ( rex & 1 ) << 3 );
            dn = mod == 0 ? 0 : mod == 1 ? 1 : 4;
            disp = dn == 0 ? 0 : dn == 1 ? (int8_t)rnd( 256 ) : (int)rnd( 4096 ) - 2048;
            movimm( base, tgt );
        }
    }
    static const uint8_t segments[] = { 0x26, 0x2e, 0x36, 0x3e }; // these have no effect, whether they're before or after another prefix
    if ( 0 == rnd( 16 ) )
        emit( segments[rnd( 4 )] );
    if ( pfx )
        emit( pfx );
    if ( 0 == rnd( 16 ) )
        emit( segments[rnd( 4 )] );
    if ( rex )
        emit( rex );
    for ( int o : op )
        emit( o );
    emit( mod << 6 | reg << 3 | rm );
    if ( sib >= 0 )
        emit( sib );
    if ( dn )
    {
        if ( mod == 0 && rm == 5 && !mode32 )
        {
            disp = (int64_t)tgt - (int64_t)( guest_base + 0x1000 + code.size() + 4 + immn );
        }
        emit_n( disp, dn );
    }
    if ( immn )
        emit_n( rnd( 2 ) ? rng() : (uint64_t)(int64_t)(int8_t)rnd( 256 ), immn );
}
// one random integer instruction (with whatever setup it needs to stay in bounds)
static void one()
{
    switch ( rnd( mode32 ? 62 : 60 ) )
    {
    case 0:
    case 1:
    case 2:
    case 3:
    {
        int m = rnd( 8 ) << 3;
        int k = rnd( 4 );
        ins( k & 1 && !rnd( 4 ) ? 0x66 : 0, { m | k }, -1, 0, 0 );
        break;
    }
    case 4:
    {
        int m = rnd( 8 ) << 3;
        emit( m | 4 );
        emit( rng() );
        break;
    }
    case 5:
    {
        int m = rnd( 8 ) << 3;
        if ( !mode32 && rnd( 2 ) )
            emit( 0x48 );
        emit( m | 5 );
        emit_n( rng(), 4 );
        break;
    }
    case 6:
    {
        int m = rnd( 8 ) << 3;
        emit( 0x66 );
        emit( m | 5 );
        emit_n( rng(), 2 );
        break;
    }
    case 7:
    case 8:
        ins( 0, { 0x80 }, rnd( 8 ), 0, 1 );
        break;
    case 9:
        ins( 0, { 0x81 }, rnd( 8 ), 0, 4 );
        break;
    case 10:
        ins( 0x66, { 0x81 }, rnd( 8 ), 0, 2, 0 );
        break;
    case 11:
    case 12:
    case 13:
        ins( rnd( 4 ) ? 0 : 0x66, { 0x83 }, rnd( 8 ), 0, 1 );
        break;
    case 14:
        ins( 0, { 0x84 }, -1, 0, 0 );
        break;
    case 15:
        ins( rnd( 4 ) ? 0 : 0x66, { 0x85 }, -1, 0, 0 );
        break;
    case 16:
        ins( 0, { 0x88 }, -1, 0, 0 );
        break;
    case 17:
        ins( rnd( 4 ) ? 0 : 0x66, { 0x89 }, -1, 0, 0 );
        break;
    case 18:
        ins( 0, { 0x8a }, -1, 0, 0 );
        break;
    case 19:
        ins( rnd( 4 ) ? 0 : 0x66, { 0x8b }, -1, 0, 0 );
        break;
    case 20:
        ins( 0, { 0x8d }, -1, 2, 0 );
        break;
    case 21:
        if ( !mode32 && rnd( 2 ) )
            emit( 0x48 );
        emit( rnd( 2 ) ? 0x98 : 0x99 );
        break;
    case 22:
        if ( rnd( 2 ) )
        {
            emit( 0xa8 );
            emit( rng() );
        }
        else
        {
            if ( !mode32 && rnd( 2 ) )
                emit( 0x48 );
            emit( 0xa9 );
            emit_n( rng(), 4 );
        }
        break;
    case 23:
        if ( !mode32 && rnd( 2 ) )
            emit( 0x40 | rnd( 16 ) & ~8 );
        emit( 0xb0 | rnd( 8 ) );
        emit( rng() );
        break;
    case 24:
    {
        int r = rnd( mode32 ? 8 : 16 );
        movimm( r, edge() );
        break;
    }
    case 25:
    case 26:
        ins( 0, { 0xc0 }, rnd( 6 ) == 5 ? 7 : rnd( 6 ), 0, 1 );
        break;
    case 27:
    case 28:
    case 29:
    {
        int o = rnd( 7 );
        if ( o == 6 )
            o = 7;
        ins( rnd( 4 ) ? 0 : 0x66, { 0xc1 }, o, 0, 1 );
        break;
    }
    case 30:
    {
        int o = rnd( 7 );
        if ( o == 6 )
            o = 7;
        ins( rnd( 4 ) ? 0 : 0x66, { 0xd1 }, o, 0, 0 );
        break;
    }
    case 31:
    {
        int o = rnd( 7 );
        if ( o == 6 )
            o = 7;
        ins( rnd( 4 ) ? 0 : 0x66, { 0xd3 }, o, 0, 0 );
        break;
    }
    case 32:
    {
        int o = rnd( 7 );
        if ( o == 6 )
            o = 7;
        ins( 0, { 0xd0 }, o, 0, 0 );
        break;
    }
    case 33:
        ins( 0, { 0xc6 }, 0, 0, 1 );
        break;
    case 34:
        if ( rnd( 3 ) )
            ins( 0, { 0xc7 }, 0, 0, 4 );
        else
            ins( 0x66, { 0xc7 }, 0, 0, 2, 0 );
        break;
    case 35:
        ins( 0, { 0xf6 }, 0, 0, 1 );
        break;
    case 36:
        if ( rnd( 3 ) )
            ins( 0, { 0xf7 }, 0, 0, 4 );
        else
            ins( 0x66, { 0xf7 }, 0, 0, 2, 0 );
        break;
    case 37:
        ins( 0, { 0xf6 }, rnd( 2 ) ? 2 : rnd( 2 ) ? 3 : 4, 0, 0 );
        break;
    case 38:
        ins( rnd( 4 ) ? 0 : 0x66, { 0xf7 }, 2 + rnd( 4 ), 0, 0 );
        break;
    case 39:
        ins( 0, { 0xfe }, rnd( 2 ), 0, 0 );
        break;
    case 40:
        ins( rnd( 4 ) ? 0 : 0x66, { 0xff }, rnd( 2 ), 0, 0 );
        break;
    case 41:
        ins( 0, { 0x69 }, -1, 0, 4 );
        break;
    case 42:
        ins( rnd( 4 ) ? 0 : 0x66, { 0x6b }, -1, 0, 1 );
        break;
    case 43:
        ins( rnd( 4 ) ? 0 : 0x66, { 0x0f, 0xaf }, -1, 0, 0 );
        break;
    case 44:
    case 45:
    {
        if ( rnd( 2 ) )
        {
            emit( 0x70 | rnd( 16 ) );
            emit( 1 );
        }
        else
        {
            emit( 0x0f );
            emit( 0x80 | rnd( 16 ) );
            emit_n( 1, 4 );
        }
        emit( 0x90 );
        break;
    }
    case 46:
        ins( 0, { 0x0f, 0x90 | (int)rnd( 16 ) }, rnd( 8 ), 0, 0 );
        break;
    case 47:
        ins( rnd( 4 ) ? 0 : 0x66, { 0x0f, 0x40 | (int)rnd( 16 ) }, -1, 0, 0 );
        break;
    case 48:
    {
        static const int o[] = { 0xb6, 0xb7, 0xbe, 0xbf };
        ins( 0, { 0x0f, o[rnd( 4 )] }, -1, 0, 0 );
        break;
    }
    case 49:
        ins( 0x66, { 0x0f, rnd( 2 ) ? 0xb6 : 0xbe }, -1, 0, 0 );
        break;
    case 50:
        if ( !mode32 && rnd( 2 ) )
            emit( 0x40 | rnd( 16 ) );
        emit( 0x0f );
        emit( 0xc8 | rnd( 8 ) );
        break;
    case 51:
        ins( rnd( 4 ) ? 0 : 0x66, { 0x0f, 0xa3 }, -1, 1, 0 );
        break;
    case 52:
        movimm( 4, guest_base + 0x30000 );
        switch ( rnd( 6 ) )
        {
        case 0:
            emit( 0x50 | rnd( 8 ) );
            emit( 0x58 | rnd( 8 ) );
            break;
        case 1:
            emit( 0x68 );
            emit_n( rng(), 4 );
            emit( 0x58 | rnd( 8 ) );
            break;
        case 2:
            emit( 0x6a );
            emit( rng() );
            emit( 0x58 | rnd( 8 ) );
            break;
        case 3:
            emit( 0xe8 );
            emit_n( 1, 4 );
            emit( 0x90 );
            emit( 0x58 | rnd( 8 ) );
            break;
        case 4:
            ins( 0, { 0xff }, 6, 0, 0 );
            break;
        case 5:
        {
            emit( 0x68 );
            size_t at = code.size();
            emit_n( 0, 4 );
            emit( rnd( 2 ) ? 0xc3 : 0xc2 );
            if ( code.back() == 0xc2 )
                emit_n( 16, 2 );
            emit( 0x90 );
            uint64_t t = guest_base + 0x1000 + code.size();
            for ( int i = 0; i < 4; i++ )
                code[at + i] = (uint8_t)( t >> ( 8 * i ) );
            break;
        }
        }
        break;
    case 53:
        movimm( 5, guest_base + 0x30000 + rnd( 100 ) );
        emit( 0xc9 );
        break;
    case 54:
    {
        emit( 0x90 );
        int r = rnd( mode32 ? 8 : 16 );
        size_t at = code.size() + ( mode32 ? 1 : 2 );
        movimm( r, 0 );
        if ( r > 7 )
            emit( 0x41 );
        emit( 0xff );
        emit( ( rnd( 2 ) ? 0xe0 : 0xd0 ) | ( r & 7 ) );
        emit( 0x90 );
        uint64_t t = guest_base + 0x1000 + code.size();
        for ( int i = 0; i < 4; i++ )
            code[at + i] = (uint8_t)( t >> ( 8 * i ) );
        break;
    }
    case 55:
        ins( rnd( 2 ) ? 0x66 : 0, { 0x0f, 0x1f }, 0, 2, 0, 0 );
        break;
    case 56:
        ins( 0x66, { 0x0f, rnd( 2 ) ? 0xbc : 0xbd }, -1, 0, 0 );
        break;
    case 57:
        emit( rnd( 3 ) == 0 ? 0xf8 : rnd( 2 ) ? 0xf9 : 0xf5 );
        break;
    case 58:
        if ( rnd( 2 ) )
        {
            emit( 0xf3 );
            emit( 0x0f );
            emit( 0x1e );
            emit( 0xfa );
        }
        else
            ins( 0, { 0x0f, 0xa4 }, -1, 0, 1 );
        break;
    case 59:
        if ( !mode32 )
            ins( 0, { 0x63 }, -1, 0, 0, 1 );
        break;
    case 60:
        emit( 0x40 | rnd( 16 ) );
        break;
    case 61:
    {
        int o = rnd( 4 );
        emit( 0xa0 | o );
        emit_n( ptr(), 4 );
        break;
    }
    }
}
// one random SSE instruction
static void sse()
{
    switch ( rnd( 14 ) )
    {
    case 0:
    {
        static const int o[] = { 0x10, 0x11, 0x28, 0x29 };
        ins( rnd( 2 ) ? 0x66 : 0, { 0x0f, o[rnd( 4 )] }, -1, 0, 0 );
        break;
    }
    case 1:
    {
        ins( rnd( 2 ) ? 0xf2 : 0xf3, { 0x0f, 0x10 | (int)rnd( 2 ) }, -1, 0, 0 );
        break;
    }
    case 2:
    {
        ins( rnd( 2 ) ? 0x66 : 0xf3, { 0x0f, rnd( 2 ) ? 0x6f : 0x7f }, -1, 0, 0 );
        break;
    }
    case 3:
        ins( 0x66, { 0x0f, 0xe7 }, -1, 2, 0 );
        break;
    case 4:
        ins( rnd( 2 ) ? 0xf2 : 0xf3, { 0x0f, 0x2a }, -1, 0, 0 );
        break;
    case 5:
        ins( rnd( 2 ) ? 0x66 : 0, { 0x0f, 0x2e | (int)rnd( 2 ) }, -1, 0, 0 );
        break;
    case 6:
    case 7:
    {
        static const int o[] = { 0x58, 0x59, 0x5c, 0x5e };
        static const int p[] = { 0xf2, 0xf3, 0x66, 0 };
        ins( p[rnd( 4 )], { 0x0f, o[rnd( 4 )] }, -1, 0, 0 );
        break;
    }
    case 8:
    case 9:
    {
        static const int o[] = { 0x54, 0x57, 0x6c, 0xdb, 0xeb, 0xef, 0x74, 0x76, 0xda };
        ins( 0x66, { 0x0f, o[rnd( 9 )] }, -1, 0, 0 );
        break;
    }
    case 10:
        ins( 0x66, { 0x0f, rnd( 2 ) ? 0x6e : 0x7e }, -1, 0, 0 );
        break;
    case 11:
        ins( 0xf3, { 0x0f, 0x7e }, -1, 0, 0 );
        break;
    case 12:
        ins( 0x66, { 0x0f, 0xd6 }, -1, 2, 0 );
        break;
    case 13:
        if ( rnd( 2 ) )
            ins( 0x66, { 0x0f, 0xd7 }, -1, 1, 0 );
        else
            ins( 0, { 0x0f, 0x57 }, -1, 0, 0 );
        break;
    }
}

// The program file is little-endian on every host.
static FILE *prog_file;
static void put_file( uint64_t v, int n )
{
    for ( int i = 0; i < n; i++ )
        fputc( (int)( v >> ( 8 * i ) ) & 255, prog_file );
}
static uint64_t get_file( int n )
{
    uint64_t v = 0;
    for ( int i = 0; i < n; i++ )
        v |= (uint64_t)(uint8_t)fgetc( prog_file ) << ( 8 * i );
    return v;
}
int main( int ac, char **av )
{
    if ( ac < 3 || ( !strcmp( av[1], "dump" ) && ac < 5 ) )
    {
        printf( "usage: fuzz dump file count seed [ints] | fuzz play file [program|x]\n" );
        return 1;
    }
    bool dump = !strcmp( av[1], "dump" );
    prog_file = fopen( av[2], dump ? "wb" : "rb" );
    if ( !prog_file )
    {
        puts( "no file" );
        return 1;
    }
    uint64_t n = dump ? strtoull( av[3], 0, 10 ) : 0;
    uint64_t seed = dump ? strtoull( av[4], 0, 10 ) : 0;
    bool ints = dump && ac > 5;
    int show = !dump && ac > 3 ? atoi( av[3] ) : -1;
    if ( dump )
        put_file( n, 4 );
    else
        n = get_file( 4 );
    vector<uint8_t> init( guest_size );
    uint32_t lf = 12345;
    for ( auto &x : init )
    {
        lf = lf * 1103515245u + 12345u;
        x = (uint8_t)( lf >> 16 );
    }
    for ( uint64_t t = 0; t < n; t++ )
    {
        uint64_t r[16], x[32], fl;
        if ( dump )
        {
            rng.seed( seed * 1000003 + t );
            mode32 = t & 1;
            code.clear();
            int k = 1 + rnd( 30 );
            bool f = !ints && rnd( 3 ) == 0;
            for ( int i = 0; i < k; i++ )
            {
                if ( f && rnd( 2 ) )
                    sse();
                else
                    one();
                movimm( 4, guest_base + 0x30000 );
            }
            emit( 0x0f );
            emit( 0x05 );
            put_file( mode32, 1 );
            put_file( code.size(), 4 );
            for ( auto z : code )
                put_file( z, 1 );
            for ( int i = 0; i < 16; i++ )
            {
                uint64_t e = edge();
                put_file( mode32 ? e & 0xffffffff : e, 8 );
            }
            for ( int i = 0; i < 32; i++ )
                put_file( xedge(), 8 );
            put_file( 2 | ( rng() & 0x8d5 ), 8 );
            continue;
        }
        mode32 = get_file( 1 ) != 0;
        code.resize( get_file( 4 ) );
        for ( auto &z : code )
            z = (uint8_t)get_file( 1 );
        for ( int i = 0; i < 16; i++ )
            r[i] = get_file( 8 );
        for ( int i = 0; i < 32; i++ )
            x[i] = get_file( 8 );
        fl = get_file( 8 );
        bool xo = ac > 3 && !strcmp( av[3], "x" );
        if ( xo )
            show = -1;
        if ( show >= 0 && (int)t != show )
            continue;
        vector<uint8_t> mem = init;
        memcpy( &mem[0x1000], code.data(), code.size() );
        x64 cpu( mem, guest_base, guest_base + 0x1000, 0x1000, guest_base + 0x30000 );
        cpu.Mode32( mode32 );
        for ( int i = 0; i < 16; i++ )
        {
            if ( i != 4 )
                cpu.regs[i].q = r[i];
            cpu.xregs[i].set64( 0, x[2 * i] );
            cpu.xregs[i].set64( 1, x[2 * i + 1] );
        }
        cpu.rflags = fl;
        uint64_t cnt = cpu.run();
        uint64_t h = 1469598103934665603ull;
#define MIX( v ) h = ( h ^ (uint64_t)( v ) ) * 1099511628211ull, h ^= h >> 29
        for ( int i = 0; i < 16; i++ )
        {
            MIX( cpu.regs[i].q );
            MIX( cpu.xregs[i].get64( 0 ) );
            MIX( cpu.xregs[i].get64( 1 ) );
        }
        MIX( cpu.rflags );
        MIX( cnt );
        MIX( cpu.rip );
        for ( size_t i = 0; i + 8 <= guest_size; i += 8 )
        {
            uint64_t w;
            memcpy( &w, &mem[i], 8 );
            w = guest64( w );
            MIX( w );
        }
        if ( xo )
        {
            h = 1;
            for ( int i = 0; i < 16; i++ )
            {
                MIX( cpu.xregs[i].get64( 0 ) );
                MIX( cpu.xregs[i].get64( 1 ) );
            }
        }
        if ( show < 0 )
            printf( "%016llx\n", (unsigned long long)h );
        else
        {
            for ( auto z : code )
                printf( "%02x ", z );
            puts( "" );
            for ( int i = 0; i < 16; i++ )
                printf( "r%d %016llx x %016llx %016llx\n", i, (unsigned long long)cpu.regs[i].q,
                        (unsigned long long)cpu.xregs[i].get64( 0 ), (unsigned long long)cpu.xregs[i].get64( 1 ) );
            printf( "fl %llx cnt %llu rip %llx memh %016llx\n", (unsigned long long)cpu.rflags, (unsigned long long)cnt,
                    (unsigned long long)cpu.rip, (unsigned long long)h );
        }
    }
    fclose( prog_file );
}
