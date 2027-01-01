/*
    This is an AMD64 emulator. It supports just real mode, long mode, 64-bit mode.
    Integer, x87, and SSE2 are partially implemented. MMX is in x64mmx.hxx. No other vector instructions are implemented at all (AVX/etc.).
    That's a tiny fraction of the CPU but enough to run the regression test static Linux binaries.
    There is also a 32-bit x86 compatibility mode controlled by member variable mode32. This can be used to run 32-bit binaries.
    Prefix code 0x67 selects the alternate address size: 32-bit addresses in 64-bit mode and 16-bit addresses in 32-bit mode.
    Tested with C/ASM regression tests in the c_tests folder, Fortran tests in f_tests, and Rust tests in rust_tests.
    Runs Linux versions of the Open Watcom 32-bit compiler and FPC 32-bit and 64-bit Pascal compilers.
    Also tested running nested emulators and their regression tests: this one (x64os/x32os), sparcos, m68, rvos, armos, ntvao, ntvcm, ntvdm
    Builds and runs on both little and big endian machines for 32 and 64 bit. set TARGET_BIG_ENDIAN for those machines.

    Written by David Lee in October & November 2025

    Useful:
        https://www.felixcloutier.com/x86/
        https://software.intel.com/en-us/download/intel-64-and-ia-32-architectures-sdm-combined-volumes-1-2a-2b-2c-2d-3a-3b-3c-3d-and-4
        https://wiki.osdev.org/X86-64_Instruction_Encoding#Mandatory_prefix
        http://ref.x86asm.net/coder64.html
        http://ref.x86asm.net/coder64.html#two-byte

    Notes about why the code is the way it is:
        * generally, only instructions used in the test suite are implemented to avoid having a bunch of untested code.
        * the disassembler roughly uses Intel syntax, not GNU's syntax that reverses argument order, because that's what I grew up with.
        * much of the code could be optimized if it didn't have to run on big-endian machines.

    Most 32-bit instructions are from the i386. Exceptions include:
        * 486:                cmpxchg, xadd, invlpg, bswap, invd, wbinvd, (late models): cpuid
        * 586 (pentium):      cmpxchg8b, rdtsc, cpuid
        * 686 (pentium pro):  cmov, fcmov, sysenter/sysexit, fcomi, fcomip, fucomi, fucomip
        * 686 (pentium II):   mmx
        * 686 (pentium III):  sse, psn
        * Pentium IV:         sse2, sse3, pause, lfence/mfence/sfence, cflush, monitor/mwait, cmpxchg16b, (late models): ssse3, x86-64
        * nehalem:            sse4.1, sse4.2, popcnt
        * westmere:           aes, pclmulqdq
        * sandy bridge:       avx
        * haswell:            fma, avx2, lzcnt
        * goldmont:           sha
        * sapphire rapids:    amx
*/

#define NOMINMAX

#include <stdint.h>
#include <inttypes.h>
#include <memory.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <math.h>
#include <limits>
#include <bitset>
#include <type_traits>

using namespace std;

#include <djl_128.hxx>
#include <djltrace.hxx>
#include <djl_os.hxx>

#include "x64.hxx"

#if NATIVE_X87_LONG_DOUBLE
    #define f80_from_ld float80_t::float80_from_ld
#else
    #include "x87.hxx"
    using x87::ext80;
#endif

#define f80_from_f float80_t::float80_from_f
#define f80_from_d float80_t::float80_from_d

static const uint64_t g_NAN = 0x7ff8000000000000;
#define MY_NAN ( * (double *) & g_NAN )

template <typename T> bool my_isnan( T x ) { return ( FP_NAN == fpclassify( x ) ); } // fpclassify instead of isnan because isnan() takes a double and we don't want type conversions here from long double
template <typename T> bool my_isinf( T x ) { return ( FP_INFINITE == fpclassify( x ) ); }
template <typename T> bool my_issubnormal( T x ) { return ( FP_SUBNORMAL == fpclassify( x ) ); }

static uint32_t g_State = 0;

const uint32_t stateTraceInstructions = 1;
const uint32_t stateEndEmulation = 2;

bool x64::trace_instructions( bool t )
{
    bool prev = ( 0 != ( g_State & stateTraceInstructions ) );
    if ( t )
        g_State |= stateTraceInstructions;
    else
        g_State &= ~stateTraceInstructions;
    return prev;
} //trace_instructions

void x64::end_emulation() { g_State |= stateEndEmulation; }

static const char * register_names[16] = { "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15" };
static const char * register_names32[16] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi", "r8d", "r9d", "r10d", "r11d", "r12d", "r13d", "r14d", "r15d" };
static const char * register_names16[16] = { "ax", "cx", "dx", "bx", "sp", "bp", "si", "di", "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w" };
static const char * register_names8[16] = { "al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil", "r8b", "r9b", "r10b", "r11b", "r12b", "r13b", "r14b", "r15b" };
static const char * register_names8_old[8] = { "al", "cl", "dl", "bl", "ah", "ch", "dh", "bh" };
static const char * segment_register_names[ 8 ] = { "es", "cs", "ss", "ds", "fs", "gs", "invalid_segment", "invalid_segment" };
static const char * xmm_names[16] = { "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15" };
static const char * math_names[8] = { "add", "or", "addc", "sbb", "and", "sub", "xor", "cmp" };
static const char * condition_names[16] = { "o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g" };
static const char * shift_names[ 8 ] = { "rol", "ror", "rcl", "rcr", "sal", "shr", "!invalid!", "sar" };
static const char * float_d9_e8[ 7 ] = { "fld1", "fldl2t", "fldl2e", "fldpi", "fldlg2", "fldln2", "fldz" };
static const double float_d9_e8_constants[ 7 ] = { 1.0, 3.3219280949, 1.44269504088, 3.14159265358979, 0.301029995664, 0.6931471805599453, 0.0 };
static const char * float_d9_f0[ 8 ] = { "f2xm1 st", "fyl2x st1, st", "fptan st", "fpatan st1, st", "fxtract st", "fprem1 st, st1", "fdecstp", "fincstp" };
static const char * float_d9_f8[ 8 ] = { "fprem st, st1", "fyl2xp1 st1, st", "fsqrt st", "fsincos st", "frndint st", "fscale st, st1", "fsin st", "fcos st" };

template <typename T> inline void do_swap( T & a, T & b ) { T tmp = a; a = b; b = tmp; }

#if defined( __GNUC__ ) && !defined( __APPLE__ ) && !defined( __clang__ )     // bogus warning in g++ (Ubuntu 11.4.0-1ubuntu1~22.04) 11.4.0
#pragma GCC diagnostic ignored "-Wformat="
#endif

static const char trace_hex_digits[] = "0123456789abcdef";

static char * trace_hex( char * dst, uint64_t value )
{
    char digits[ 16 ];
    char * end = digits + sizeof( digits );
    char * start = end;
    do
    {
        *--start = trace_hex_digits[ value & 15 ];
        value >>= 4;
    } while ( value );
    while ( start != end )
        *dst++ = *start++;
    return dst;
}

static bool is_ignored_segment_prefix( uint8_t op ) { return ( 0x26 == ( op & 0xe7 ) ); } // es, cs, ss, and ds

void x64::trace_state()
{
    uint64_t rip_save = rip;
    PrefixInfo prefix_save = _prefix;
    uint8_t op = getui8( rip );
    if ( ( 0x66 == op ) || ( 0x67 == op ) || ( !mode32 && ( op >= 0x40 ) && ( op <= 0x4f ) ) ||
         ( 0xf3 == op ) || ( 0xf2 == op ) || is_ignored_segment_prefix( op ) ) // skip prefix opcodes and show them with their target instruction
        return;

    // tracer.TraceBinaryData( getmem( 0x82df881 ), 4, 2 ); // source of above .//

    uint64_t ip = _instruction_start;

    rip++;

    static const char * previous_symbol = 0;
    uint64_t offset;
    const char * symbol_name = emulator_symbol_lookup( ip, offset );

    if ( symbol_name == previous_symbol )
        symbol_name = "";
    else
        previous_symbol = symbol_name;

    char symbol_offset[40];
    symbol_offset[ 0 ] = 0;

    if ( 0 != symbol_name[ 0 ] )
    {
        if ( 0 != offset )
            snprintf( symbol_offset, _countof( symbol_offset ), " + %" PRIx64, offset );
        strcat( symbol_offset, "\n             " );
    }

    char reg_string[ 16 * ( 3 + 1 + 16 + 1 ) + 1 ]; // name, colon, value, space, terminator
    char * next_reg = reg_string;
    const char * const * trace_register_names = mode32 ? register_names32 : register_names;
    int reg_count = mode32 ? 8 : 16;
    for ( uint8_t r = 0; r < reg_count; r++ )
        if ( 0 != regs[ r ].q )
        {
            const char * name = trace_register_names[ r ];
            while ( *name )
                *next_reg++ = *name++;
            *next_reg++ = ':';
            next_reg = trace_hex( next_reg, regs[ r ].q );
            *next_reg++ = ' ';
        }
    *next_reg = 0;

    char instruction_bytes[ 16 ] = "               ";
    uint64_t memory_offset = ip - base;
    if ( ip >= base && memory_offset < mem_size )
    {
        uint64_t available = mem_size - memory_offset;
        unsigned count = ( available < 5 ) ? (unsigned) available : 5;
        const uint8_t * bytes = mem + memory_offset;
        for ( unsigned i = 0; i < count; i++ )
        {
            uint8_t byte = bytes[ i ];
            instruction_bytes[ 3 * i ] = trace_hex_digits[ byte >> 4 ];
            instruction_bytes[ 3 * i + 1 ] = trace_hex_digits[ byte & 15 ];
        }
    }

    #ifdef __mc68000__
    // for a __mc68000__ limitation this must be split into two traces
    tracer.Trace( "rip %8llx %s%s ", ip, symbol_name, symbol_offset );
    tracer.Trace( "%s%s%s => ", instruction_bytes, reg_string, render_flags() );
    #else
    tracer.Trace( "rip %8llx %s%s %s%s%s => ", ip, symbol_name, symbol_offset, instruction_bytes, reg_string, render_flags() );
    #endif

    switch( op )
    {
        case 0x00: case 0x08: case 0x10: case 0x18: case 0x20: case 0x28: case 0x30: case 0x38:  // math r/m8, r8.
        {
            decode_rm();
            uint8_t math = ( op >> 3 ) & 7;
            tracer.Trace( "%sb %s, %s\n", math_names[ math ], rm_string( 1 ), register_name( _reg, 1 ) );
            break;
        }
        case 0x01: case 0x09: case 0x11: case 0x19: case 0x21: case 0x29: case 0x31: case 0x39:  // math r/m, r
        {
            decode_rm();
            uint8_t math = ( op >> 3 ) & 7;
            tracer.Trace( "%s %s, %s\n", math_names[ math ], rm_string( op_width() ), register_name( _reg, op_width() ) );
            break;
        }
        case 0x02: case 0x0a: case 0x12: case 0x1a: case 0x22: case 0x2a: case 0x32: case 0x3a:  // math r8, rm/8.
        {
            decode_rm();
            uint8_t math = ( op >> 3 ) & 7;
            tracer.Trace( "%sb %s, %s\n", math_names[ math ], register_name( _reg, 1 ), rm_string( 1 ) );
            break;
        }
        case 0x03: case 0x0b: case 0x13: case 0x1b: case 0x23: case 0x2b: case 0x33: case 0x3b: // math r, r/m
        {
            decode_rm();
            uint8_t math = ( op >> 3 ) & 7;
            tracer.Trace( "%s %s, %s\n", math_names[ math ], register_name( _reg, op_width() ), rm_string( op_width() ) );
            break;
        }
        case 0x04: case 0x0c: case 0x14: case 0x1c: case 0x24: case 0x2c: case 0x34: case 0x3c: // math al, imm8
        {
            uint8_t math = ( op >> 3 ) & 7;
            tracer.Trace( "%s al, %#x\n", math_names[ math ], get_rip8() );
            break;
        }
        case 0x05: case 0x0d: case 0x15: case 0x1d: case 0x25: case 0x2d: case 0x35: case 0x3d: // math ax, imm16 / math eax, imm32 / math rax, se( imm32 )
        {
            uint8_t math = ( op >> 3 ) & 7;
            decode_rex();
            if ( 0x66 == _prefix.size )
            {
                uint16_t imm = get_rip16();
                tracer.Trace( "%sw ax, %#x\n", math_names[ math ], imm );
            }
            else
            {
                int32_t imm = get_rip32();
                if ( _rex.W )
                    tracer.Trace( "%sq rax, %#llx\n", math_names[ math ], (int64_t) imm );
                else
                    tracer.Trace( "%sd eax, %#x\n", math_names[ math ], imm );
            }
            break;
        }
        case 0x06: case 0x0e: case 0x16: case 0x1e: // push es, cs, ss, ds
        {
            if ( mode32 )
                tracer.Trace( "push %s\n", segment_register_names[ ( op >> 3 ) & 3 ] );
            else
                unhandled();
            break;
        }
        case 0x07: case 0x17: case 0x1f: // pop es, ss, ds. cs is invalid
        {
            if ( mode32 )
                tracer.Trace( "pop %s\n", segment_register_names[ ( op >> 3 ) & 3 ] );
            else
                unhandled();
            break;
        }
        case 0x0f:
        {
            uint8_t op1 = get_rip8();

            if ( is_mmx( op1 ) )
            {
                trace_mmx( op1 );
                break;
            }

            switch( op1 )
            {
                case 0x38: // three-byte opcode map 0F 38
                {
                    uint8_t op2 = get_rip8();
                    decode_rm();

                    if ( 0xf0 == op2 || 0xf1 == op2 ) // movbe
                    {
                        if ( 3 == _mod || 0 != _prefix.sse2_repeat )
                            unhandled();
                        uint8_t width = op_width();
                        if ( 0xf0 == op2 )
                            tracer.Trace( "movbe %s, %s\n", register_name( _reg, width ), rm_string( width ) );
                        else
                            tracer.Trace( "movbe %s, %s\n", rm_string( width ), register_name( _reg, width ) );
                    }
                    else if ( 0xf6 == op2 && ( 0x66 == _prefix.size || 0xf3 == _prefix.sse2_repeat ) )
                    {
                        uint8_t width = _rex.W ? 8 : 4;
                        tracer.Trace( "%s %s, %s\n", ( 0xf3 == _prefix.sse2_repeat ) ? "adox" : "adcx",
                                      register_name( _reg, width ), rm_string( width ) );
                    }
                    else if ( 0x8a == op2 ) // movrs r8, m8
                    {
                        if ( mode32 || 3 == _mod || 0 != _prefix.size || 0 != _prefix.sse2_repeat )
                            unhandled();
                        tracer.Trace( "movrs %s, %s\n", register_name( _reg, 1 ), rm_string( 1 ) );
                    }
                    else if ( 0x8b == op2 ) // movrs r16/r32/r64, m16/m32/m64
                    {
                        if ( mode32 || 3 == _mod || 0 != _prefix.sse2_repeat )
                            unhandled();
                        tracer.Trace( "movrs %s, %s\n", register_name( _reg, op_width() ), rm_string( op_width() ) );
                    }
                    else if ( 0xf9 == op2 ) // movdiri m32/m64, r32/r64
                    {
                        if ( 3 == _mod || 0 != _prefix.size || 0 != _prefix.sse2_repeat )
                            unhandled();
                        uint8_t width = _rex.W ? 8 : 4;
                        tracer.Trace( "movdiri %s, %s\n", rm_string( width ), register_name( _reg, width ) );
                    }
                    else if ( 0xf8 == op2 && 0x66 == _prefix.size ) // movdir64b reg, m512
                    {
                        if ( 3 == _mod || 0 != _prefix.sse2_repeat )
                            unhandled();
                        uint8_t addr_width = mode32 ? 4 : 8;
                        tracer.Trace( "movdir64b %s, %s\n", register_name( _reg, addr_width ), rm_string( 8 ) );
                    }
                    else
                        unhandled();
                    break;
                }
                case 0:
                {
                    decode_rm();
                    switch ( _reg )
                    {
                        case 4: { tracer.Trace( "verr %s\n", rm_string( 2 ) ); break; } // verr r/m16
                        case 5: { tracer.Trace( "verw %s\n", rm_string( 2 ) ); break; } // verw r/m16
                        default: { unhandled(); }
                    }
                    break;
                }
                case 5:
                {
                    tracer.Trace( "syscall\n" );
                    break;
                }
                case 0x0d:
                {
                    decode_rm();
                    switch ( _reg )
                    {
                        case 1: { tracer.Trace( "prefetchw\n" ); }
                        default: { unhandled(); }
                    }
                    break;
                }
                case 0x10:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // movupd xmm1, xmm2/m128 move 128 bits of unaligned double from xmm2/mem to xmm1
                        tracer.Trace( "movupd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else if ( 0xf2 == _prefix.sse2_repeat ) // movsd xmm1, xmm2/m64. move scalar double from source to xmm1
                        tracer.Trace( "movsd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else if ( 0xf3 == _prefix.sse2_repeat ) // movss xmm1, xmm2/m32
                        tracer.Trace( "movss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else // movups xmm, xmm/m128. move unaligned 128 bits of single precision fp from xmm/mem to xmm
                        tracer.Trace( "movups %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    break;
                }
                case 0x11:
                {
                    decode_rm();
                    if ( 0xf2 == _prefix.sse2_repeat ) // movsd xmm1/m64, xmm2  move scalar double from xmm2 to xmm1/m64
                        tracer.Trace( "movsd %s, %s\n", rm_string( 8, true ), xmm_names[ _reg ] );
                    else if ( 0xf3 == _prefix.sse2_repeat ) // movss xmm1/m64, xmm2  move scalar float from xmm2 to xmm1/m64
                        tracer.Trace( "movss %s, %s\n", rm_string( 4, true ), xmm_names[ _reg ] );
                    else if ( 0x66 == _prefix.size ) // movupd xmm2/m128, xmm1   move 128 bits of unaligned packed double precision fp from xmm1 to xmm2/mem
                        tracer.Trace( "movupd %s, %s\n", rm_string( 8, true ), xmm_names[ _reg ] );
                    else   // movups xmm2/m128, xmm1   move 128 bits of unaligned packed single precision fp from xmm1 to xmm2/mem
                        tracer.Trace( "movups %s, %s\n", rm_string( 4, true ), xmm_names[ _reg ] );
                    break;
                }
                case 0x12:
                {
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // movlpd xmm1, m64. moves double from m64 to low qword of xmm1 and doesn't touch high qword
                        tracer.Trace( "movlpd %s, %s\n", xmm_names[ _reg ], rm_string( 8 ) );
                    else if ( 3 == _mod ) // movhlps xmm1, xmm2   move two packed floats from high qw of xmm2 to low qw of xmm1
                        tracer.Trace( "movhlps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else // movlps xmm1, m64   move two floats from m64 to low qw of xmm1
                        tracer.Trace( "movlps %s, %s\n", xmm_names[ _reg ], rm_string( 4 ) );
                    break;
                }
                case 0x13: // movl packed. no scalar forms
                {
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // movlpd m64, xmm1  moves double from m64 to low qword of xmm1 and doesn't touch high qword
                        tracer.Trace( "movlpd %s, %s\n", rm_string( 8 ), xmm_names[ _reg ] );
                    else // movlps m64, xmm1
                        tracer.Trace( "movlps %s, %s\n", rm_string( 4 ), xmm_names[ _reg ] );
                    break;
                }
                case 0x14: // unpckl packed. no scalar forms
                {
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // unpcklpd xmm1, xmm2/m128 unpack doubles from low of xmm1 and xmm2/m128
                        tracer.Trace( "unpcklpd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else // unpcklps xmm1, xmm2/m128 unpack singles from low of xmm1 and xmm2/m128
                        tracer.Trace( "unpcklps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    break;
                }
                case 0x15: // unpckh packed. no scalar forms
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // unpckhpd xmm1, xmm2/m128
                        tracer.Trace( "unpckhpd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else // unpckhps xmm1, xmm2/m128
                        tracer.Trace( "unpckhps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    break;
                }
                case 0x16: // mov packed. no scalar forms
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // movhpd xmm1, m64. moves double from m64 to high qword of xmm1 and doesn't touch low qword
                        tracer.Trace( "movhpd %s, %s\n", xmm_names[ _reg ], rm_string( 8 ) );
                    else if ( 3 == _mod )
                        tracer.Trace( "movlhps %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        tracer.Trace( "movhps %s, %s\n", xmm_names[ _reg ], rm_string( 8 ) );
                    break;
                }
                case 0x17:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // movhpd m64, xmm1. moves double from high qword of xmm1 to m64
                        tracer.Trace( "movhpd %s, %s\n", rm_string( 8 ), xmm_names[ _reg ] );
                    else   // movlhps m64, xmm1  or movlhps xmm1, xmm2
                        tracer.Trace( "movhps %s, %s\n", rm_string( 8, true ), xmm_names[ _reg ] );
                    break;
                }
                case 0x18:
                {
                    decode_rm();
                    switch ( _reg )
                    {
                        case 0: case 1: case 2: case 3: { tracer.Trace( "prefetch\n" ); break; }
                        default: { unhandled(); }
                    }
                    break;
                }
                case 0x1e:
                {
                    uint8_t op2 = getui8( rip );
                    if ( 0xfa == op2 ) // endbr64
                        tracer.Trace( "endbr64\n" );
                    else if ( 0xfb == op2 ) // endbr32
                        tracer.Trace( "endbr32\n" );
                    else
                    {
                        decode_rm();
                        if ( 1 == _reg ) // rdsspq / rdsspd
                            tracer.Trace( "rdsspq\n" );
                        else
                            unhandled();
                    }
                    break;
                }
                case 0x1f:
                {
                    tracer.Trace( "nopl\n" );
                    break;
                }
                case 0x28: // movaps xmm, xmm/m128   move aligned packed single precision fp values from xmm2/m128 to xmm1. and movapd
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "movapd %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else
                        tracer.Trace( "movaps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    break;
                }
                case 0x29:
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();

                    if ( 0x66 == _prefix.size ) // movapd xmm2/m128, xmm1
                        tracer.Trace( "movapd %s, %s\n", rm_string( 8, true ), xmm_names[ _reg ] );
                    else   // movaps xmm/m128, xmm   move aligned packed single precision fp values from xmm1 to xmm2/m128
                        tracer.Trace( "movaps %s, %s\n", rm_string( 4, true ), xmm_names[ _reg ] );
                    break;
                }
                case 0x2a: // cvtsi2sd xmm1, r32/m32   convert dword to scalar double
                {
                    decode_rm();
                    // packed forms are mmx/emms, not sse2
                    if ( 0x66 == _prefix.size )
                        unhandled();
                    if ( 0xf2 == _prefix.sse2_repeat )
                        tracer.Trace( "cvtsi2sd %s, %s\n", xmm_names[ _reg ], rm_string( op_width() ) );
                    else if ( 0xf3 == _prefix.sse2_repeat )
                        tracer.Trace( "cvtsi2ss %s, %s\n", xmm_names[ _reg ], rm_string( op_width() ) );
                    else
                        unhandled();
                    break;
                }
                case 0x2c: // cvttsd2si r32/r64, xmm1/m64  convert scalar double to signed integer. truncate
                {
                    decode_rm();
                    // packed forms are mmx/emms, not sse2
                    if ( 0xf2 == _prefix.sse2_repeat )
                        tracer.Trace( "cvttsd2si %s, %s\n", register_name( _reg, _rex.W ? 8 : 4 ), rm_string( 8, true ) );
                    else if ( 0xf3 == _prefix.sse2_repeat )
                        tracer.Trace( "cvttss2si %s, %s\n", register_name( _reg, _rex.W ? 8 : 4 ), rm_string( 4, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x2d: // cvtsd2si r, xmm1/m64.  convert scalar double fp from xmm1/m64 into signed integer. use current mxcsr rounding mode
                {
                    decode_rm();
                    if ( 0xf2 == _prefix.sse2_repeat )
                        tracer.Trace( "cvtsd2si %s, %s\n", register_name( _reg, _rex.W ? 8 : 4 ), rm_string( 8, true ) );
                    else if ( 0xf3 == _prefix.sse2_repeat )
                        tracer.Trace( "cvtss2si %s, %s\n", register_name( _reg, _rex.W ? 8 : 4 ), rm_string( 4, true ) );
                    else
                        unhandled();
                }
                case 0x2e: // ucomisd xmm1, xmm2/m64   compare low doubles and set eflags accordingly
                {
                    decode_rm();
                    if ( 0 == _prefix.sse2_repeat )
                    {
                        if ( 0x66 == _prefix.size )
                            tracer.Trace( "ucomisd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                        else
                            tracer.Trace( "ucomiss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    }
                    else
                        unhandled();
                    break;
                }
                case 0x2f:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )// comisd xmm1, xmm2/m32  compare low double scalar values and set eflags
                        tracer.Trace( "comisd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else if ( 0 == _prefix.sse2_repeat ) // comiss xmm1, xmm2/m32  compare low float scalar values and set eflags
                        tracer.Trace( "comiss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x31: // rdtsc
                {
                    tracer.Trace( "rdtsc\n" );
                    break;
                }
                case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: // cmovcc reg, r/m
                case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
                {
                    decode_rm();
                    tracer.Trace( "cmov%s %s, %s\n", condition_names[ op1 & 0xf ], register_name( _reg, op_width() ), rm_string( op_width() ) );
                    break;
                }
                case 0x50:
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0x66 == _prefix.size ) // movmskpd reg, xmm. extract 2-bit sign mask from xmm and store in reg. the upper bits are filled with zeroes
                        tracer.Trace( "movmskpd %s, %s\n", register_name( _reg, 4 ), rm_string( 8, true ) );
                    else // movmkps reg, xmm    extract 4 bit sign mask from xmm and store in reg
                        tracer.Trace( "movmskps %s, %s\n", register_name( _reg, 4 ), rm_string( 8, true ) );
                    break;
                }
                case 0x51:
                {
                    decode_rm();
                    if ( 0xf2 == _prefix.sse2_repeat ) // sqrtsd xmm1, xmm2/m64  sqrt of low double
                        tracer.Trace( "sqrtsd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else if ( 0xf3 == _prefix.sse2_repeat ) // sqrtss xmm1 / xmm2/m32  sqrt of low float
                        tracer.Trace( "sqrtss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else if ( 0x66 == _prefix.size ) // sqrtpd xmm1, xmm2/m128  compute sqrt of packed doubles
                        tracer.Trace( "sqrtpd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else if ( 0 == _prefix.sse2_repeat && 0 == _prefix.size ) // sqrtps xmm1, xmm2/m128. compute sqrt of packed singles
                        tracer.Trace( "sqrtps %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x52:
                {
                    decode_rm();
                    if ( 0 != _prefix.size || 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0xf3 == _prefix.sse2_repeat ) // rcpss xmm1, xmm2/m32  compute reciprocal of square root of the float in xmm2/m32 and store result in xmm1
                        tracer.Trace( "rsqrtss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else // rsqrtps xmm1, xmm2/m128 compute reciprocals of the square roots of packed floats
                        tracer.Trace( "rsqrtps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    break;
                }
                case 0x53:
                {
                    decode_rm();
                    // packed forms are mmx/emms, not sse2
                    if ( 0 != _prefix.size )
                        unhandled();
                    if ( 0xf3 == _prefix.sse2_repeat ) // rcpss xmm1, xmm2/m32  compute reciprocal of the float in xmm2/m32 and store result in xmm1
                        tracer.Trace( "rcpss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else if ( 0 == _prefix.sse2_repeat ) // rcpps xmm1, xmm2/m128  compute reciprocals of the packed floats in xmm2/m128 and store results in xmm1
                        tracer.Trace( "rcpps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x54: // andpd xmm, xmm/m128   bitwise and of doubles and singles
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "andpd %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else
                        tracer.Trace( "andps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    break;
                }
                case 0x55: // andnps/andnpd xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    bool wide = ( 0x66 == _prefix.size );
                    tracer.Trace( "andnp%c %s, %s\n", wide ? 'd' : 's', xmm_names[ _reg ], rm_string( wide ? 8 : 4, true ) );
                    break;
                }
                case 0x56: // orps/orpd xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    bool wide = ( 0x66 == _prefix.size );
                    tracer.Trace( "orp%c %s, %s\n", wide ? 'd' : 's', xmm_names[ _reg ], rm_string( wide ? 8 : 4, true ) );
                    break;
                }
                case 0x57: // xorpd/xorps xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    bool wide = ( 0x66 == _prefix.size );
                    tracer.Trace( "xorp%c %s, %s\n", wide ? 'd' : 's', xmm_names[ _reg ], rm_string( wide ? 8 : 4, true ) );
                    break;
                }
                case 0x58:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // addpd xmm1, xmm2/m128   add packed double values
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        tracer.Trace( "addpd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    }
                    else
                    {
                        if ( 0xf2 == _prefix.sse2_repeat ) // addsd xmm1, xmm2/m64
                            tracer.Trace( "addsd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // addss xmm1, xmm2/m64
                            tracer.Trace( "addss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else if ( 0 == _prefix.sse2_repeat )
                            tracer.Trace( "addps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else
                            unhandled();
                    }
                    break;
                }
                case 0x59:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // mulpd xmm1, xmm2/m128   multiply packed double values
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        tracer.Trace( "mulpd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    }
                    else
                    {
                        if ( 0xf2 == _prefix.sse2_repeat ) // mulsd xmm1, xmm2/m64
                            tracer.Trace( "mulsd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // mulss xmm1, xmm2/m64
                            tracer.Trace( "mulss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else if ( 0 == _prefix.sse2_repeat )
                            tracer.Trace( "mulps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else
                            unhandled();
                    }
                    break;
                }
                case 0x5a:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // cvtpd2ps xmm1, xmm2/m128   convert two packed doubles in 2 to two floats in 1
                        tracer.Trace( "cvtpd2ps %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else if ( 0xf3 == _prefix.sse2_repeat ) // cvtss2sd xmm1, xmm2/m32   convert scalar float to scalar double
                        tracer.Trace( "cvtss2sd %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else if ( 0xf2 == _prefix.sse2_repeat ) // cvtsd2ss xmm1, xmm2/m32   convert scalar double to scalar float
                        tracer.Trace( "cvtsd2ss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else // cvtps2pd xmm1, xmm2/m64 convert two packed floats in 2 to two packed doubles in 1
                        tracer.Trace( "cvtps2pd %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    break;
                }
                case 0x5b:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size && 0 == _prefix.sse2_repeat ) // cvtps2dq xmm1, xmm2/m128
                        tracer.Trace( "cvtps2dq %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else if ( 0 != _prefix.size )
                        unhandled();
                    else if ( 0xf3 == _prefix.sse2_repeat ) // cvttps2dq xmm1, xmm2/m128   convert 4 packed floats to signed dwords using trucation
                        tracer.Trace( "cvttps2dq %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else if ( 0 == _prefix.sse2_repeat ) // cvtdq2ps xmm1, xmm2/m128   convert 4 packed signed dwords from xmm2/m128 t 4 packed signed floats in xmm1
                        tracer.Trace( "cvtdq2ps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x5c:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // subpd xmm1, xmm2/m128   subtract packed double values
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        tracer.Trace( "subpd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    }
                    else
                    {
                        if ( 0xf2 == _prefix.sse2_repeat ) // subsd xmm1, xmm2/m64
                            tracer.Trace( "subsd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // subss xmm1, xmm2/m64
                            tracer.Trace( "subss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else if ( 0 == _prefix.sse2_repeat )
                            tracer.Trace( "subps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else
                            unhandled();
                    }
                    break;
                }
                case 0x5d:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // minpd xmm1, xmm2/m128   min packed double values
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        tracer.Trace( "minpd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    }
                    else
                    {
                        if ( 0xf2 == _prefix.sse2_repeat ) // minsd xmm1, xmm2/m64
                            tracer.Trace( "minsd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // minss xmm1, xmm2/m64
                            tracer.Trace( "minss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else if ( 0 == _prefix.sse2_repeat )
                            tracer.Trace( "minps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else
                            unhandled();
                    }
                    break;
                }
                case 0x5e:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // divpd xmm1, xmm2/m128   divide packed double values
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        tracer.Trace( "divpd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    }
                    else
                    {
                        if ( 0xf2 == _prefix.sse2_repeat ) // divsd xmm1, xmm2/m64
                            tracer.Trace( "divsd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // divss xmm1, xmm2/m64
                            tracer.Trace( "divss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else if ( 0 == _prefix.sse2_repeat )
                            tracer.Trace( "divps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else
                            unhandled();
                    }
                    break;
                }
                case 0x5f:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // maxpd xmm1, xmm2/m128   max packed double values
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        tracer.Trace( "maxpd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    }
                    else
                    {
                        if ( 0xf2 == _prefix.sse2_repeat ) // maxsd xmm1, xmm2/m64
                            tracer.Trace( "maxsd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // maxss xmm1, xmm2/m64
                            tracer.Trace( "maxss %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else if ( 0 == _prefix.sse2_repeat )
                            tracer.Trace( "maxps %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                        else
                            unhandled();
                    }
                    break;
                }
                case 0x60: // punpcklbw xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "punpcklbw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x61: // punpcklwd xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "punpcklwd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x62: // punpckldq xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "punpckldq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x63:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // packsswb xmm1, xmm2/m128   convert 8 packed int16_t from xmm1 and xmm2/m128 into 16 packed int8_t using signed saturation
                        tracer.Trace( "packsswb %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x64: // pcmpgtb xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pcmpgtb %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x65: // pcmpgtw xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pcmpgtw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x66: // pcmpgtd xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pcmpgtd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x67: // packuswb xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "packuswb %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x68: // punpckhbw xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "punpckhbw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x69: // punpckhwd xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "punpckhwd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x6a: // punpckhdq xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "punpckhdq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x6b:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // packssdw xmm1, xmm2/m128  converts 4 packed dwords from xmm1 and xmm2/m128 into 8 packed signed word integers using signed saturation
                        tracer.Trace( "packssdw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x6c: // punpcklqdq xmm, xmm/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "punpcklqdq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x6d: // punpckhqdq xmm, xmm/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "punpckhqdq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x6e: // movd xmm, r/m32   movq xmm, r/m64
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                    {
                        if ( _rex.W )
                            tracer.Trace( "movq %s, %s\n", xmm_names[ _reg ], rm_string( 8 ) );
                        else
                            tracer.Trace( "movd %s, %s\n", xmm_names[ _reg ], rm_string( 4 ) );
                    }
                    else
                        unhandled();
                    break;
                }
                case 0x6f: // movdqa xmm1, xmm2/m128   move 128 bits of aligned packed integer values from xmm2/m128 to xmm1
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "movdqa %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else if ( 0xf3 == _prefix.sse2_repeat )
                        tracer.Trace( "movdqu %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                    {
                        tracer.Trace( "_prefix.sse2_repeat %#x, _prefix.size %#x\n", _prefix.sse2_repeat, _prefix.size );
                        unhandled();
                    }
                    break;
                }
                case 0x70:
                {
                    decode_rm();
                    if ( 0xf2 == _prefix.sse2_repeat ) // pshuflw xmm1, xmm2/m128, imm8
                        tracer.Trace( "pshuflw %s, %s, %#x\n", xmm_names[ _reg ], rm_string( 8, true ), get_rip8() );
                    else if ( 0xf3 == _prefix.sse2_repeat ) // pshufhw xmm1, xmm2/m128, imm8
                        tracer.Trace( "pshufhw %s, %s, %#x\n", xmm_names[ _reg ], rm_string( 8, true ), get_rip8() );
                    else if ( 0x66 == _prefix.size ) // pshufd xmm, xmm/m128, imm8
                        tracer.Trace( "pshufd %s, %s, %#x\n", xmm_names[ _reg ], rm_string( 8, true ), get_rip8() );
                    else
                        unhandled();
                    break;
                }
                case 0x71:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                    {
                        uint8_t shift = get_rip8();
                        if ( 2 == _reg ) // psrlw
                            tracer.Trace( "psrlw %s, %u\n", xmm_names[ _rm ], shift );
                        else if ( 4 == _reg ) // psraw xmm1, imm8 shift signed words
                            tracer.Trace( "psraw %s, %u\n", xmm_names[ _rm ], shift );
                        else if ( 6 == _reg ) // psllw
                            tracer.Trace( "psllw %s, %u\n", xmm_names[ _rm ], shift );
                        else
                            unhandled();
                    }
                    else
                        unhandled();
                    break;
                }
                case 0x72:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                    {
                        uint8_t shift = get_rip8();
                        if ( 2 == _reg ) // psrld xmm1, imm8
                            tracer.Trace( "psrld %s, %u\n", xmm_names[ _rm ], shift );
                        else if ( 4 == _reg ) // psrad
                            tracer.Trace( "psrad %s, %u\n", xmm_names[ _rm ], shift );
                        else if ( 6 == _reg ) // pslld
                            tracer.Trace( "pslld %s, %u\n", xmm_names[ _rm ], shift );
                        else
                            unhandled();
                    }
                    else
                        unhandled();
                    break;
                }
                case 0x73:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                    {
                        if ( 2 == _reg ) // psrlq xmm1, imm8   shift quad right logical
                            tracer.Trace( "psrlq %s, %u\n", xmm_names[ _rm ], get_rip8() );
                        else if ( 3 == _reg ) // psrldq xmm1, imm8   shift dquad right logical
                            tracer.Trace( "psrldq %s, %u\n", xmm_names[ _rm ], get_rip8() );
                        else if ( 6 == _reg ) // psllq xmm1, imm8
                            tracer.Trace( "psllq %s, %u\n", xmm_names[ _rm ], get_rip8() );
                        else if ( 7 == _reg ) // pslldq xmm1, imm8   shift dquad left logical
                            tracer.Trace( "pslldq %s, %u\n", xmm_names[ _rm ], get_rip8() );
                        else
                            unhandled();
                    }
                    else
                        unhandled();
                    break;
                }
                case 0x74:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // pcmpeqb xmm, xmm/m128   compare packed bytes in rm to r for equality. if eq, set byte to 1 else 0
                        tracer.Trace( "pcmpeqb %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x75:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // pcmpeqw xmm, xmm/m128   compare packed words in rm to r for equality. if eq, set byte to 1 else 0
                        tracer.Trace( "pcmpeqw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x76:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // pcmpeqd xmm/m128, xmm   compare packed doublewords in xmm/m128 and xmm1 for equality
                        tracer.Trace( "pcmpeqd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0x7e: // movq r/m64, xmm
                {
                    if ( 0xf3 == _prefix.sse2_repeat )
                    {
                        decode_rm();
                        tracer.Trace( "movq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    }
                    else if ( 0x66 == _prefix.size ) // mov r/m, xmm
                    {
                        decode_rm();
                        tracer.Trace( "mov%c %s, %s\n", _rex.W ? 'q' : 'd', rm_string( _rex.W ? 8 : 4 ), xmm_names[ _reg ] );
                    }
                    else
                        unhandled();
                    break;
                }
                case 0x7f:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size || 0xf3 == _prefix.sse2_repeat ) // movdqa xmm2/m128, xmm1   move aligned packed integer values. or movdqu (unaligned)
                        tracer.Trace( "movdq%c %s, %s\n", ( 0x66 == _prefix.size ) ? 'a' : 'u', rm_string( 8, true ), xmm_names[ _reg ] );
                    else
                        unhandled();
                    break;
                }
                case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87: // jcc rel32
                case 0x88: case 0x89: case 0x8a: case 0x8b: case 0x8c: case 0x8d: case 0x8e: case 0x8f:
                {
                    int64_t disp = (int32_t) get_rip32();
                    tracer.Trace( "j%s %lld  # %#llx\n", condition_names[ op1 & 0xf ], disp, rip + disp );
                    break;
                }
                case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: // setcc
                case 0x98: case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
                {
                    decode_rm();
                    tracer.Trace( "set%s %s\n", condition_names[ op1 & 0xf ], rm_string( 1 ) );
                    break;
                }
                case 0xa2: // cpuid
                {
                    tracer.Trace( "cpuid\n" );
                    break;
                }
                case 0xa3: // bt r/m, r 16/32/64
                {
                    decode_rm();
                    tracer.Trace( "bt %s, %s\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
                    break;
                }
                case 0xa4: // shld r/m, r, imm   double precision left shift and fill with bits from r
                {
                    decode_rm();
                    uint8_t imm = get_rip8();
                    tracer.Trace( "shld %s, %s, %u\n", rm_string( op_width() ), register_name( _reg, op_width() ), imm );
                    break;
                }
                case 0xa5: // shld r/m, r, cl   double precision left shift and fill with bits from r
                {
                    decode_rm();
                    tracer.Trace( "shld %s, %s, cl\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
                    break;
                }
                case 0xab: // bts r/m, r 16/32/64
                {
                    decode_rm();
                    tracer.Trace( "bts %s, %s\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
                    break;
                }
                case 0xac: // shrd r/m, r, imm   double precision right shift and fill with bits from left
                {
                    decode_rm();
                    uint8_t imm8 = get_rip8();
                    tracer.Trace( "shrd %s, %s, %u\n", rm_string( op_width() ), register_name( _reg, op_width() ), imm8 );
                    break;
                }
                case 0xad: // shrd r/m, r, cl   double precision right shift and fill with bits from r
                {
                    decode_rm();
                    tracer.Trace( "shrd %s, %s, cl\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
                    break;
                }
                case 0xae: // fxsave / fxrstor / ldmxcsr / stmxcsr / fences / clflush
                {
                    uint8_t imm = get_rip8();
                    if ( 0xe8 == imm )
                        tracer.Trace( "lfence\n" );
                    else if ( 0xf0 == imm )
                        tracer.Trace( "mfence\n" );
                    else if ( 0xf8 == imm )
                        tracer.Trace( "sfence\n" );
                    else
                    {
                        rip--;
                        decode_rm();
                        if ( _reg <= 1 && _mod < 3 )
                            tracer.Trace( "%s%s %s\n", ( 0 == _reg ) ? "fxsave" : "fxrstor", _rex.W ? "64" : "", rm_string( 8 ) );
                        else if ( 2 == _reg )
                            tracer.Trace( "ldmxcsr %s\n", rm_string( 8 ) );
                        else if ( 3 == _reg )
                            tracer.Trace( "stmxcsr %s\n", rm_string( 8 ) );
                        else if ( 7 == _reg && _mod < 3 )
                            tracer.Trace( "clflush %s\n", rm_string( 1 ) );
                        else
                            unhandled();
                    }
                    break;
                }
                case 0xaf: // imul r, r/m  in 16, 32, and 64
                {
                    decode_rm();
                    tracer.Trace( "imul %s, %s\n", register_name( _reg, op_width() ), rm_string( op_width() ) );
                    break;
                }
                case 0xb0: // cmpxchg r/m8, r8
                {
                    decode_rm();
                    tracer.Trace( "cmpxchg %s, %s\n", rm_string( 1 ), register_name( _reg, 1 ) );
                    break;
                }
                case 0xb1: // cmpxchg r/m, r   16, 32, 64 compare ax with r/m
                {
                    decode_rm();
                    tracer.Trace( "cmpxchg %s, %s\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
                    break;
                }
                case 0xb3: // btr r/m, r  (16, 32, 64 bit test and reset)
                {
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    decode_rm();
                    tracer.Trace( "btr %s, %s\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
                    break;
                }
                case 0xb6: // movzbq reg, r/m8
                {
                    decode_rm();
                    tracer.Trace( "movzxb %s, %s\n", register_name( _reg, op_width() ), rm_string( 1 ) );
                    break;
                }
                case 0xb7: // movzbq reg, r/m16
                {
                    decode_rm();
                    tracer.Trace( "movzxw %s, %s\n", register_name( _reg, op_width() ), rm_string( 2 ) );
                    break;
                }
                case 0xb8:
                {
                    if ( 0xf3 == _prefix.sse2_repeat ) // popcnt
                    {
                        decode_rm();
                        tracer.Trace( "popcnt %s, %s\n", register_name( _reg, op_width() ), rm_string( op_width() ) );
                    }
                    else
                        unhandled();
                    break;
                }
                case 0xba:
                {
                    decode_rm();
                    uint8_t imm = get_rip8();
                    if ( 4 == _reg ) // bt r/m imm8 (16, 32, 64 bit bit test)
                        tracer.Trace( "bt %s, %u\n", rm_string( op_width() ), imm );
                    else if ( 5 == _reg ) // bts r/m, imm8  (16, 32, 64 bit test and set)
                        tracer.Trace( "bts %s, %u\n", rm_string( op_width() ), imm );
                    else if ( 6 == _reg ) // btr r/m, imm8  (16, 32, 64 bit test and reset)
                        tracer.Trace( "btr %s, %u\n", rm_string( op_width() ), imm );
                    else if ( 7 == _reg ) // btc r/m, imm8  (16, 32, 64 bit test and complement)
                        tracer.Trace( "btc %s, %u\n", rm_string( op_width() ), imm );
                    else
                        unhandled();
                    break;
                }
                case 0xbb: // btc r/m, r  (16, 32, 64 bit test and reset)
                {
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    decode_rm();
                    tracer.Trace( "btc %s, %s\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
                    break;
                }
                case 0xbc: // bsf/tzcnt r, r/m   16, 32, 64
                {
                    decode_rm();
                    tracer.Trace( ( 0xf3 == _prefix.sse2_repeat ) ? "tzcnt %s, %s\n" : "bsf %s, %s\n",
                                  register_name( _reg, op_width() ), rm_string( op_width() ) );
                    break;
                }
                case 0xbd: // bsr/lzcnt r, r/m   16, 32, 64
                {
                    decode_rm();
                    tracer.Trace( ( 0xf3 == _prefix.sse2_repeat ) ? "lzcnt %s, %s\n" : "bsr %s, %s\n",
                                  register_name( _reg, op_width() ), rm_string( op_width() ) );
                    break;
                }
                case 0xbe: // movsx r, r/m. 16/32/64 from 8
                {
                    decode_rm();
                    tracer.Trace( "movsx %s, %s\n", register_name( _reg, op_width() ), rm_string( 1 ) );
                    break;
                }
                case 0xbf: // movsx r, r/m16. 32/64 from 16
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        unhandled();
                    tracer.Trace( "movsx %s, %s\n", register_name( _reg, op_width() ), rm_string( 2 ) );
                    break;
                }
                case 0xc0: // xadd r/m8, r8
                {
                    decode_rm();
                    tracer.Trace( "xadd %s, %s\n", rm_string( 1 ), register_name( _reg, 1 ) );
                    break;
                }
                case 0xc1: // xadd r/m, r  16/32/64
                {
                    decode_rm();
                    tracer.Trace( "xadd %s, %s\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
                    break;
                }
                case 0xc2: // cmpps / cmppd / cmpsd / cmpss xmm1, xmm2/m128, imm8   compare floats/doubles using bits2:0 of imm8 as a comparison predicate
                {
                    decode_rm();
                    uint8_t imm = get_rip8();
                    if ( 0x66 == _prefix.size ) // packed double
                        tracer.Trace( "cmppd %s, %s, %#x\n", xmm_names[ _reg ], rm_string( 8, true ), imm );
                    else if ( 0xf2 == _prefix.sse2_repeat ) // scalar double
                        tracer.Trace( "cmpsd %s, %s, %#x\n", xmm_names[ _reg ], rm_string( 8, true ), imm );
                    else if ( 0xf3 == _prefix.sse2_repeat ) // scalar single
                        tracer.Trace( "cmpss %s, %s, %#x\n", xmm_names[ _reg ], rm_string( 8, true ), imm );
                    else // packed single
                        tracer.Trace( "cmpps %s, %s, %#x\n", xmm_names[ _reg ], rm_string( 4, true ), imm );
                    break;
                }
                case 0xc4:
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    uint8_t imm = get_rip8();
                    if ( 0x66 == _prefix.size ) // pinsrw xmm, r32/m16, imm8
                        tracer.Trace( "pinsrw %s, %s, %u\n", xmm_names[ _reg ], rm_string( 2, true ), imm );
                    else
                        unhandled();
                    break;
                }
                case 0xc5: // pextrw reg, xmm, imm8
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pextrw %s %s, %u\n", register_name( _reg, ( _rex.W ? 8 : 4 ) ), xmm_names[ _rm ], get_rip8() );
                    else
                        unhandled();
                    break;
                }
                case 0xc6:
                {
                    decode_rm();
                    uint8_t imm8 = get_rip8();
                    if ( 0x66 == _prefix.size ) // shufpd xmm, xmm/m128, imm8
                        tracer.Trace( "shufpd, %s, %s, %#x\n", xmm_names[ _reg ], rm_string( 8, true ), imm8 );
                    else // shufps xmm, xmm/m128, imm8
                        tracer.Trace( "shufps, %s, %s, %#x\n", xmm_names[ _reg ], rm_string( 8, true ), imm8 );
                    break;
                }
                case 0xc7:
                {
                    decode_rm();
                    if ( 1 == _reg )
                    {
                        if ( _rex.W )
                            tracer.Trace( "cmpxchg16b %s  # m128\n", rm_string( 8 ) );
                        else
                            tracer.Trace( "cmpxchg8b %s  # m64\n", rm_string( 8 ) );
                    }
                    else if ( 6 == _reg || 7 == _reg )
                    {
                        if ( 3 != _mod || 0 != _prefix.sse2_repeat )
                            unhandled();
                        tracer.Trace( "%s %s\n", ( 6 == _reg ) ? "rdrand" : "rdseed",
                                      register_name( _rm, _rex.W ? 8 : ( 0x66 == _prefix.size ) ? 2 : 4 ) );
                    }
                    else
                        unhandled();
                    break;
                }
                case 0xc8: case 0xc9: case 0xca: case 0xcb: case 0xcc: case 0xcd: case 0xce: case 0xcf: // bswap r32/r64
                {
                    if ( 0 != _prefix.size || 0 != _prefix.sse2_repeat )
                        unhandled();
                    _rm = ( op1 & 7 );
                    decode_rex();
                    tracer.Trace( "bswap %s\n", register_name( _rm, _rex.W ? 8 : 4 ) );
                    break;
                }
                case 0x2b: // movntps / movntpd m128, xmm1
                {
                    decode_rm();
                    tracer.Trace( "%s %s, %s\n", ( 0x66 == _prefix.size ) ? "movntpd" : "movntps", rm_string( 8, true ), xmm_names[ _reg ] );
                    break;
                }
                case 0xc3: // movnti m32/m64, r32/r64
                {
                    decode_rm();
                    tracer.Trace( "movnti %s, %s\n", rm_string( _rex.W ? 8 : 4 ), register_name( _reg, _rex.W ? 8 : 4 ) );
                    break;
                }
                case 0xd1: case 0xe1: case 0xf1: // psrlw / psraw / psllw xmm1, xmm2/m128
                case 0xdc: case 0xdd: case 0xe8: case 0xe9: case 0xec: case 0xed: // paddusb/w, psubsb/w, paddsb/w
                case 0xe0: case 0xe3: case 0xf5: // pavgb, pavgw, pmaddwd
                {
                    decode_rm();
                    const char * name = ( 0xd1 == op1 ) ? "psrlw" : ( 0xe1 == op1 ) ? "psraw" : ( 0xf1 == op1 ) ? "psllw" :
                                        ( 0xdc == op1 ) ? "paddusb" : ( 0xdd == op1 ) ? "paddusw" : ( 0xe8 == op1 ) ? "psubsb" :
                                        ( 0xe9 == op1 ) ? "psubsw" : ( 0xec == op1 ) ? "paddsb" : ( 0xed == op1 ) ? "paddsw" :
                                        ( 0xe0 == op1 ) ? "pavgb" : ( 0xe3 == op1 ) ? "pavgw" : "pmaddwd";
                    if ( 0x66 == _prefix.size && 0 == _prefix.sse2_repeat )
                        tracer.Trace( "%s %s, %s\n", name, xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xf7: // maskmovdqu xmm1, xmm2
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size && 3 == _mod )
                        tracer.Trace( "maskmovdqu %s, %s\n", xmm_names[ _reg ], xmm_names[ _rm ] );
                    else
                        unhandled();
                    break;
                }
                case 0xd2:
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0x66 == _prefix.size ) // psrld xmm1, xmm2/m128   shift dwords in xmm1 right by amount specified
                        tracer.Trace( "psrld %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xd3:
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0x66 == _prefix.size ) // psrlq xmm1, xmm2/m128   shift qwords right while shifting in 0s
                        tracer.Trace( "psrlq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xd4:
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0x66 == _prefix.size )  // paddq xmm1, xmm2/m128
                        tracer.Trace( "paddq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xd5:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // pmullw xmm1, xmm2/m128  multiply signed words and store low 16 bits of results
                        tracer.Trace( "pmullw %s, %s\n", xmm_names[ _reg ], rm_string( 2, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xd6: // movq r/m64, xmm
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "movq %s, %s\n", rm_string( 8, true ), xmm_names[ _reg ] );
                    else
                        unhandled();
                    break;
                }
                case 0xd7: // pmovmskb reg, xmm
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pmovmskb %s, %s\n", register_names[ _reg ], xmm_names[ _rm ] );
                    else
                        unhandled();
                    break;
                }
                case 0xd8: // psubsub xmm1, xmm2/m128 subtract unsigned bytes and saturate result
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "psubusb %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xd9: // psubsuw xmm1, xmm2/m128 subtract unsigned words and saturate result
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "psubusw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xda: // pminub xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pminub %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xdb:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // pand xmm1, xmm2/m128
                        tracer.Trace( "pand %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xde: // pmaxub xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pmaxub %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xdf: // pandn xmm1, xmm2/m128
                {
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pandn %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xe2:
                {
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // psrad xmm1, xmm2/m128   shift signed dword in xmm1 right by xmm2/m128
                        tracer.Trace( "psrad %s, %s\n",  xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xe4: // pmulhuw xmm1, xmm2/m128
                {
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pmulhuw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xe5:
                {
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // pmulhw xmm1, xmm2/m128   multiply packed signed words and store high 16 bits of results
                        tracer.Trace( "pmulhw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xe6:
                {
                    decode_rm();
                    if ( 0xf3 == _prefix.sse2_repeat ) // cvtdq2pd xmm1, xmm2/m64  convert two packed signed dword ints from xmm2/mem to 2 double fp values in xmm1
                        tracer.Trace( "cvtdq2pd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else if ( 0x66 == _prefix.size ) // cvttpd2dq xmm1, xmm2/m128  convert two doubles to two signed dword integers
                        tracer.Trace( "cvttpd2dq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else if ( 0xf2 == _prefix.sse2_repeat ) // cvtpd2dq xmm1, xmm2/m128
                        tracer.Trace( "cvtpd2dq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xe7:
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size ) // movntdq m128, xmm1  move packed integers from xmm to mm using non-temporal hint
                        tracer.Trace( "movntdq %s, %s\n", rm_string( 8, true ), xmm_names[ _reg ] );
                    else
                        unhandled();
                    break;
                }
                case 0xea: // pminsw xmm, xmm/m128
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pminsw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xeb: // por xmm, xmm/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "por %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xee: // pmaxsw xmm, xmm/m128
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pmaxsw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xef: // pxor xmm, xmm/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pxor %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xf2:
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0x66 == _prefix.size ) // pslld xmm1, xmm2/m128   shift dwords left while shifting in 0s
                        tracer.Trace( "pslld %s, %s\n", xmm_names[ _reg ], rm_string( 4, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xf3:
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0x66 == _prefix.size ) // psllq xmm1, xmm2/m128   shift qwords left while shifting in 0s
                        tracer.Trace( "psllq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xf4: // pmuludq xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "pmuludq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xf6: // psadbw xmm1, xmm2/m128  compute absolute differences on bytes and store results in low words of each part of result
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "psadbw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xf8: // psubb xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "psubb %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xf9: // psubw xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "psubw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xfa: // psubd xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "psubd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xfb:
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "psubq %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xfc: // paddb xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "paddb %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xfd: // paddw xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "paddw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                case 0xfe: // paddd xmm1, xmm2/m128
                {
                    decode_rm();
                    if ( 0x66 == _prefix.size )
                        tracer.Trace( "paddd %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
                    else
                        unhandled();
                    break;
                }
                default:
                    unhandled();
            }
            break;
        }
        case 0x27: // daa  decimal adjust after al addition
        {
            if ( mode32 )
                tracer.Trace( "daa\n" );
            else
                unhandled();
            break;
        }
        case 0x2f: // das  decimal adjust after al subtraction
        {
            if ( mode32 )
                tracer.Trace( "das\n" );
            else
                unhandled();
            break;
        }
        case 0x37: // aaa
        {
            if ( mode32 )
                tracer.Trace( "aaa\n" );
            else
                unhandled();
            break;
        }
        case 0x3f: // aas
        {
            if ( mode32 )
                tracer.Trace( "aas\n" );
            else
                unhandled();
            break;
        }
        case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: // REX prefix on x64 and inc on x32
        case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f: // REX prefix on x64 and dec on x32
        {
            if ( mode32 )
                tracer.Trace( "%s %s\n", ( op < 0x48 ) ? "inc" : "dec", register_name( op & 7, ( 0x66 == _prefix.size ) ? 2 : 4 ) );
            //tracer.Trace( "rex %c %c %c %c\n", (op & 8) ? 'W' : 'w', (op & 4) ? 'R' : 'r', (op & 2) ? 'X' : 'x', (op & 1) ? 'B' : 'b' );
            break;
        }
        case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: // push
        {
            _rm = op & 7;
            decode_rex();
            tracer.Trace( "push %s\n", register_name( _rm, op_width_def64() ) );
            break;
        }
        case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: // pop
        {
            _rm = op & 7;
            decode_rex();
            tracer.Trace( "pop %s\n", register_name( _rm, op_width_def64() ) );
            break;
        }
        case 0x60: // pusha/pushad (invalid in 64-bit mode)
        {
            if ( !mode32 )
                unhandled();
            tracer.Trace( "%s\n", ( 0x66 == _prefix.size ) ? "pusha" : "pushad" );
            break;
        }
        case 0x61: // popa/popad (invalid in 64-bit mode)
        {
            if ( !mode32 )
                unhandled();
            tracer.Trace( "%s\n", ( 0x66 == _prefix.size ) ? "popa" : "popad" );
            break;
        }
        case 0x63: // movsxd reg, r/m. aka gcc movslq
        {
            decode_rm();
            tracer.Trace( "movsxd %s, %s\n", register_name( _reg, op_width() ), rm_string( _rex.W ? 4 : op_width() ) );
            break;
        }
        case 0x64: case 0x65: // prefix for fs: and gs:
        {
            tracer.Trace( "prefix_segment %s  # %#llx\n", ( 0x64 == op ) ? "fs:" : "gs", ( 0x64 == op ) ? sregs[ rfs ].q : sregs[ rgs ].q );
            break;
        }
        case 0x66: // prefix x66 make operands 16-bit or xmm
        {
            tracer.Trace( "prefix66 # 16-bit or xmm op\n" );
            break;
        }
        case 0x67: // address-size override
        {
            tracer.Trace( "prefix67 # address-size override\n" );
            break;
        }
        case 0x68: // push imm16 / imm32
        {
            if ( 0x66 == _prefix.size )
                tracer.Trace( "push %#x\n", get_rip16() );
            else
                tracer.Trace( "push %#x\n", get_rip32() );
            break;
        }
        case 0x69: // imul reg, r/m, imm. 16, 32, and 64-bit values (imm 16 or 32)
        {
            decode_rm();
            if ( 0x66 == _prefix.size )
                tracer.Trace( "imul %s, %s, %d\n", register_name( _reg, 2 ), rm_string( 2 ), get_rip16() );
            else if ( _rex.W )
                tracer.Trace( "imul %s, %s, %d\n", register_name( _reg, 8 ), rm_string( 8 ), get_rip32() );
            else
                tracer.Trace( "imul %s, %s, %d\n", register_name( _reg, 4 ), rm_string( 4 ), get_rip32() );
            break;
        }
        case 0x6a: // push imm8. sign-extended to 64 bits
        {
            tracer.Trace( "push %#llx\n", (int64_t) (int8_t) get_rip8() );
            break;
        }
        case 0x6b: // imul reg, r/m, se( imm8 ). sizes 16/32/64
        {
            decode_rm();
            int8_t imm = get_rip8();
            tracer.Trace( "imul %s, %s, %lld\n", register_name( _reg, op_width() ), rm_string( op_width() ), (int64_t) imm );
            break;
        }
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77: // jcc
        case 0x78: case 0x79: case 0x7a: case 0x7b: case 0x7c: case 0x7d: case 0x7e: case 0x7f:
        {
            int8_t val = (int8_t) get_rip8();
            tracer.Trace( "j%s %d  # %#llx\n", condition_names[ op & 0xf ], val, rip + (int64_t) val );
            break;
        }
        case 0x80: // math r/m8, i8
        {
            decode_rm();
            uint8_t math = _reg;
            tracer.Trace( "%sb %s, %#x\n", math_names[ math ], rm_string( 1 ), get_rip8() );
            break;
        }
        case 0x81: // math r/m, imm32
        {
            decode_rm();
            uint8_t math = _reg;
            if ( 0x66 == _prefix.size )
                tracer.Trace( "%sw %s, %#x\n", math_names[ math ], rm_string( 2 ), get_rip16() );
            else
            {
                int64_t imm = (int32_t) get_rip32();
                tracer.Trace( "%s%c %s, %#llx\n", math_names[ math ], _rex.W ? 'q' : 'd', rm_string( op_width() ), imm );
            }
            break;
        }
        case 0x83: // math r/m, imm8
        {
            decode_rm();
            if ( 0x66 == _prefix.size )
            {
                uint16_t imm = (int16_t) (int8_t) get_rip8();
                uint8_t math = _reg;
                tracer.Trace( "%sw %s, %#x\n", math_names[ math ], rm_string( 2 ), imm );
            }
            else
            {
                int32_t imm = (int8_t) get_rip8();
                uint8_t math = _reg;
                if ( _rex.W )
                    tracer.Trace( "%sq %s, %#llx\n", math_names[ math ], rm_string( 8 ), (int64_t) imm );
                else
                    tracer.Trace( "%sd %s, %#x\n", math_names[ math ], rm_string( 4 ), imm );
            }
            break;
        }
        case 0x84: // test r/m8, r8
        {
            decode_rm();
            tracer.Trace( "test %s, %s\n", rm_string( 1 ), register_name( _reg, 1 ) );
            break;
        }
        case 0x85: // test r/m, reg
        {
            decode_rm();
            tracer.Trace( "test %s, %s\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
            break;
        }
        case 0x86: // xchg r/m8, r8
        {
            decode_rm();
            tracer.Trace( "xchg %s, %s\n", rm_string( 1 ), register_name( _reg, 1 ) );
            break;
        }
        case 0x87: // xchg r/m, reg  16, 32, 64
        {
            decode_rm();
            tracer.Trace( "xchg %s, %s\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
            break;
        }
        case 0x88: // mov r/m8, r8
        {
            decode_rm();
            tracer.Trace( "mov %s, %s\n", rm_string( 1 ), register_name( _reg, 1 ) );
            break;
        }
        case 0x89: // mov r/m, reg
        {
            decode_rm();
            if ( 0x66 == _prefix.size )
                tracer.Trace( "movw %s, %s\n", rm_string( 2 ), register_name( _reg, 2 ) );
            else
                tracer.Trace( "mov %s, %s\n", rm_string( op_width() ), register_name( _reg, op_width() ) );
            break;
        }
        case 0x8a: // mov r8, r/m8
        {
            decode_rm();
            tracer.Trace( "mov %s, %s\n", register_name( _reg, 1 ), rm_string( 1 ) );
            break;
        }
        case 0x8b: // mov reg, r/m
        {
            decode_rm();
            tracer.Trace( "mov %s, %s\n", register_name( _reg, op_width() ), rm_string( op_width() ) );
            break;
        }
        case 0x8c: // mov r/m, sreg (only moves 16 bits)
        {
            decode_rm();
            tracer.Trace( "mov %s, %s\n", rm_string( 8 ), segment_register_names[ _reg ] );
            break;
        }
        case 0x8d: // lea
        {
            decode_rm();
            tracer.Trace( "lea %s, %s\n", register_name( _reg, op_width() ), rm_string( op_width() ) );
            break;
        }
        case 0x8e: // mov Sreg, r/m 16 or 64 (but only moves 16 bits)
        {
            decode_rm();
            tracer.Trace( "mov %s, %s\n", segment_register_names[ _reg ], rm_string( 8 ) );
            break;
        }
        case 0x8f:
        {
            decode_rm();
            switch( _reg )
            {
                case 0: { tracer.Trace( "pop %s\n", rm_string( op_width_def64() ) ); break; }
                default: unhandled();
            }
            break;
        }
        case 0x90:
            if ( 0 == ( _prefix.rex & 1 ) )
            {
                tracer.Trace( "%s\n", ( 0xf3 == _prefix.sse2_repeat ) ? "pause" : "nop" ); // aka exch ax ax
                break;
            }
            // fall through: REX.B makes it xchg r8, rax
        case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: // xchg ax, r  (widths 16, 32, 64)
        {
            _rm = op & 0xf;
            if ( 0 != _prefix.rex )
            {
                decode_rex();
                if ( _rex.W )
                    tracer.Trace( "xchg rax, %s\n", register_names[ _rm ] );
                else if ( 0x66 == _prefix.size )
                    tracer.Trace( "xchg ax, %s\n", register_names16[ _rm ] );
                else
                    tracer.Trace( "xchg eax, %s\n", register_names32[ _rm ] );
            }
            else if ( 0x66 == _prefix.size )
                tracer.Trace( "xchg ax, %s\n", register_names16[ _rm ] );
            else
                tracer.Trace( "xchg eax, %s\n", register_names32[ _rm ] );
            break;
        }
        case 0x98: // cbw/cwde/cdqe
        {
            decode_rex();
            tracer.Trace( "%s\n", _rex.W ? "cdqe" : ( 0x66 == _prefix.size ) ? "cbw" : "cwde" );
            break;
        }
        case 0x99: // cwd/cdq/cqo
        {
            decode_rex();
            tracer.Trace( "%s\n", _rex.W ? "cqo" : ( 0x66 == _prefix.size ) ? "cwd" : "cdq" );
            break;
        }
        case 0x9b: // fwait
        {
            tracer.Trace( "fwait\n" );
            break;
        }
        case 0x9c: // pushf
        {
            tracer.Trace( "pushf\n" );
            break;
        }
        case 0x9d: // popf
        {
            tracer.Trace( "popf\n" );
            break;
        }
        case 0x9e: // sahf
        {
            tracer.Trace( "sahf\n" );
            break;
        }
        case 0x9f: // lahf
        {
            tracer.Trace( "lahf\n" );
            break;
        }
        case 0xa0: // mov al, moffs8
        {
            uint64_t segment_offset = ( 0x64 == _prefix.segment ) ? sregs[ rfs ].q : ( 0x65 == _prefix.segment ) ? sregs[ rgs ].q : 0;
            tracer.Trace( "mov al, [seg:%#x]  # moffs8 %#llx\n", get_rip32(), segment_offset );
            break;
        }
        case 0xa1: // mov ax, moffs16 (also 32 and 64 bit)
        {
            decode_rex();
            uint64_t segment_offset = ( 0x64 == _prefix.segment ) ? sregs[ rfs ].q : ( 0x65 == _prefix.segment ) ? sregs[ rgs ].q : 0;
            if ( _rex.W )
                tracer.Trace( "mov rax, [%#llx] # moffs64 %#llx\n", get_rip64(), segment_offset );
            else if ( 0x66 == _prefix.size )
                tracer.Trace( "mov ax, [seg:%#x]  # moffs16 %#llx\n", get_rip32(), segment_offset );
            else
                tracer.Trace( "mov eax, [seg:%#x]  # moffs32 %#llx\n", get_rip32(), segment_offset );
            break;
        }
        case 0xa2: // mov moffs8, al
        {
            uint64_t segment_offset = ( 0x64 == _prefix.segment ) ? sregs[ rfs ].q : ( 0x65 == _prefix.segment ) ? sregs[ rgs ].q : 0;
            tracer.Trace( "mov [seg:%#x], al  # moffs8 %#llx\n", get_rip32(), segment_offset );
            break;
        }
        case 0xa3: // mov moffs16, ax (also 32 and 64 bit)
        {
            decode_rex();
            uint64_t segment_offset = ( 0x64 == _prefix.segment ) ? sregs[ rfs ].q : ( 0x65 == _prefix.segment ) ? sregs[ rgs ].q : 0;
            if ( _rex.W )
                tracer.Trace( "mov [%#llx], rax  # moffs64 %#llx\n", get_rip64(), segment_offset );
            else if ( 0x66 == _prefix.size )
                tracer.Trace( "mov [seg:%#x], ax  # moffs16 %#llx\n", get_rip32(), segment_offset );
            else
                tracer.Trace( "mov [seg:%#x], eax  # moffs32 %#llx\n", get_rip32(), segment_offset );
            break;
        }
        case 0xa4: // movsb m, m  RSI to RDI
        case 0xa5: // movsq m, m  RSI to RDI 16/32/64
        {
            decode_rex();
            if ( 0xf3 == _prefix.sse2_repeat || 0xf2 == _prefix.sse2_repeat ) // f2 is illegal but runs the same as f3
                tracer.Trace( "rep " );
            tracer.Trace( "movs%c\n", ( 0xa4 == op ) ? 'b' : ( 0x66 == _prefix.size ) ? 'w' : _rex.W ? 'q' : 'd' );
            break;
        }
        case 0xa6: // cmpsb
        case 0xa7: // cmpsw/cmpsd/cmpsq
        {
            decode_rex();
            if ( 0xf3 == _prefix.sse2_repeat )
                tracer.Trace( "repe " );
            else if ( 0xf2 == _prefix.sse2_repeat )
                tracer.Trace( "repne " );
            tracer.Trace( "cmps%c\n", ( 0xa6 == op ) ? 'b' : ( 0x66 == _prefix.size ) ? 'w' : _rex.W ? 'q' : 'd' );
            break;
        }
        case 0xa8: // test al, imm8
        {
            tracer.Trace( "test al, %#x\n", get_rip8() );
            break;
        }
        case 0xa9: // test ax, imm16    text eax, imm32   test rax, se(imm32)
        {
            decode_rex();
            if ( _rex.W )
                tracer.Trace( "test rax, %#llx\n", (int64_t) (int32_t) get_rip32() );
            else if ( 0x66 == _prefix.size )
                tracer.Trace( "test ax, %#x\n", get_rip16() );
            else
                tracer.Trace( "test eax, %#x\n", get_rip32() );
            break;
        }
        case 0xaa: // stos m8
        case 0xab: // stos
        {
            decode_rex();
            if ( 0xf3 == _prefix.sse2_repeat || 0xf2 == _prefix.sse2_repeat ) // f2 is illegal but runs the same as f3
                tracer.Trace( "rep " );
            tracer.Trace( "stos%c\n", ( 0xaa == op ) ? 'b' : ( 0x66 == _prefix.size ) ? 'w' : _rex.W ? 'q' : 'd' );
            break;
        }
        case 0xac: // lodsb
        case 0xad: // lodsw/lodsd/lodsq
        {
            decode_rex();
            if ( 0xf3 == _prefix.sse2_repeat || 0xf2 == _prefix.sse2_repeat ) // f2 is illegal but runs the same as f3
                tracer.Trace( "rep " );
            tracer.Trace( "lods%c\n", ( 0xac == op ) ? 'b' : ( 0x66 == _prefix.size ) ? 'w' : _rex.W ? 'q' : 'd' );
            break;
        }
        case 0xae: // scasb  compare al with byte at edi/rdi then set status flags
        case 0xaf: // scasw/scasd/scasq. compare a with bytes at edi/rdi then set status flags
        {
            decode_rex();
            if ( 0xf3 == _prefix.sse2_repeat )
                tracer.Trace( "repe " );
            else if ( 0xf2 == _prefix.sse2_repeat )
                tracer.Trace( "repne " );
            tracer.Trace( "scas%c\n", ( 0xae == op ) ? 'b' : ( 0x66 == _prefix.size ) ? 'w' : _rex.W ? 'q' : 'd' );
            break;
        }
        case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7: // mov r8, imm8
        {
            _rm = ( op & 7 );
            decode_rex();
            tracer.Trace( "mov %s, %#x\n", register_name( _rm, 1 ), getui8( rip ) );
            break;
        }
        case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf: // mov reg, 64-bit immediate
        {
            _rm = ( op & 7 );
            decode_rex();
            uint64_t val = 0;
            char w;
            uint8_t width;

            if ( 0x66 == _prefix.size )
            {
                w = 'w';
                val = get_rip16();
                width = 2;
            }
            else if ( _rex.W )
            {
                w = 'q';
                val = get_rip64();
                width = 8;
            }
            else
            {
                w = 'd';
                val = get_rip32();
                width = 4;
            }

            tracer.Trace( "mov%c %s, %#llx\n", w, register_name( _rm, width ), val );
            break;
        }
        case 0xc0: // shift r8/m8, imm8
        {
            decode_rm();
            tracer.Trace( "%s %s, %u\n", shift_names[ _reg ], rm_string( 1 ), get_rip8() );
            break;
        }
        case 0xc1: // sal/shr r/m, imm8
        {
            decode_rm();
            uint8_t val = get_rip8();
            tracer.Trace( "%s %s, %#x\n", shift_names[ _reg ], rm_string( op_width() ), val );
            break;
        }
        case 0xc2: // ret imm16
        {
            tracer.Trace( "ret %u\n", get_rip16() );
            break;
        }
        case 0xc3: // ret
        {
            tracer.Trace( "ret\n" );
            break;
        }
        case 0xc4: // three-byte VEX scalar integer instructions
        {
            if ( mode32 || 0 != _prefix.size || 0 != _prefix.sse2_repeat || 0 != _prefix.rex )
                unhandled();
            uint8_t vex2 = get_rip8();
            uint8_t vex3 = get_rip8();
            uint8_t map = vex2 & 0x1f;
            uint8_t vreg = (uint8_t) ( ( ~vex3 >> 3 ) & 0xf );
            bool wide = ( 0 != ( vex3 & 0x80 ) );
            if ( mode32 && wide )
                unhandled();
            uint8_t pp = vex3 & 3;
            if ( 0 != ( ( vex3 >> 2 ) & 1 ) )
                unhandled();
            _prefix.rex = 0x40;
            if ( 0 == ( vex2 & 0x80 ) )
                _prefix.rex |= 4;
            if ( 0 == ( vex2 & 0x40 ) )
                _prefix.rex |= 2;
            if ( 0 == ( vex2 & 0x20 ) )
                _prefix.rex |= 1;
            if ( wide )
                _prefix.rex |= 8;
            uint8_t opcode = get_rip8();
            decode_rm();
            uint8_t width = wide ? 8 : 4;
            if ( 2 == map && 1 == pp && opcode >= 0xe0 && opcode <= 0xef )
                tracer.Trace( "cmp%sxadd %s, %s, %s\n", condition_names[ opcode & 0xf ], rm_string( width ),
                              register_name( _reg, width ), register_name( vreg, width ) );
            else if ( 2 == map && 0 == pp && 0xf2 == opcode )
                tracer.Trace( "andn %s, %s, %s\n", register_name( _reg, width ), register_name( vreg, width ), rm_string( width ) );
            else if ( 2 == map && 0 == pp && 0xf7 == opcode )
                tracer.Trace( "bextr %s, %s, %s\n", register_name( _reg, width ), rm_string( width ), register_name( vreg, width ) );
            else if ( 2 == map && 0 == pp && 0xf3 == opcode && _reg >= 1 && _reg <= 3 )
            {
                const char * names[] = { "", "blsr", "blsmsk", "blsi" };
                tracer.Trace( "%s %s, %s\n", names[ _reg ], register_name( vreg, width ), rm_string( width ) );
            }
            else if ( 2 == map && 0 == pp && 0xf5 == opcode )
                tracer.Trace( "bzhi %s, %s, %s\n", register_name( _reg, width ), rm_string( width ), register_name( vreg, width ) );
            else if ( 2 == map && ( 2 == pp || 3 == pp ) && 0xf5 == opcode )
                tracer.Trace( "%s %s, %s, %s\n", ( 3 == pp ) ? "pdep" : "pext", register_name( _reg, width ),
                              register_name( vreg, width ), rm_string( width ) );
            else if ( 2 == map && 3 == pp && 0xf6 == opcode )
                tracer.Trace( "mulx %s, %s, %s\n", register_name( _reg, width ), register_name( vreg, width ), rm_string( width ) );
            else if ( 2 == map && 0xf7 == opcode && ( 1 == pp || 2 == pp || 3 == pp ) )
            {
                const char * name = ( 1 == pp ) ? "shlx" : ( 3 == pp ) ? "shrx" : "sarx";
                tracer.Trace( "%s %s, %s, %s\n", name, register_name( _reg, width ), rm_string( width ), register_name( vreg, width ) );
            }
            else if ( 3 == map && 3 == pp && 0xf0 == opcode )
                tracer.Trace( "rorx %s, %s, %u\n", register_name( _reg, width ), rm_string( width ), get_rip8() );
            else
                unhandled();
            break;
        }
        case 0xc6: // mov r/m8, imm8
        {
            decode_rm();
            if ( 0 == _reg )
                tracer.Trace( "movb %s, %d\n", rm_string( 1 ), get_rip8() );
            else
                unhandled();
            break;
        }
        case 0xc7: // mov r/m, imm. 32-bit zero-extended immediate value
        {
            decode_rm();
            if ( 0x66 == _prefix.size )
                tracer.Trace( "movw %s, %#x\n", rm_string( 2 ), get_rip16() );
            else if ( _rex.W )
                tracer.Trace( "movq %s, %#llx\n", rm_string( 8 ), (int64_t) (int32_t) get_rip32() );
            else
                tracer.Trace( "movd %s, %#x\n", rm_string( 4 ), get_rip32() );
            break;
        }
        case 0xc8: // enter alloc_size, nesting_level
        {
            uint16_t alloc_size = get_rip16();
            uint8_t nesting_level = get_rip8() % 32;
            tracer.Trace( "enter %u, %u\n", alloc_size, nesting_level );
            break;
        }
        case 0xc9: // leave
        {
            tracer.Trace( "leave\n" );
            break;
        }
        case 0xcd: // int imm8  (used by 32-bit machines to make linux syscalls)
        {
            tracer.Trace( "int %#x\n", get_rip8() );
            break;
        }
        case 0xd0: // shift r/m8, 1
        {
            decode_rm();
            tracer.Trace( "%s %s, 1\n", shift_names[ _reg ], rm_string( 1 ) );
            break;
        }
        case 0xd1: // shift r/m (, 1)   16/32/64
        {
            decode_rm();
            tracer.Trace( "%s %s\n", shift_names[ _reg ], rm_string( op_width() ) );
            break;
        }
        case 0xd2: // shift r/m8, cl
        {
            decode_rm();
            tracer.Trace( "%s %s, cl\n", shift_names[ _reg ], rm_string( 1 ) );
            break;
        }
        case 0xd3: // shift r/m, cl   16/32/64
        {
            decode_rm();
            tracer.Trace( "%s %s, cl\n", shift_names[ _reg ], rm_string( op_width() ) );
            break;
        }
        case 0xd4: // aam immb
        {
            tracer.Trace( "aam %u\n", get_rip8() );
            break;
        }
        case 0xd5: // aad immb
        {
            tracer.Trace( "aad %u\n", get_rip8() );
            break;
        }
        case 0xd7: // xlatb  set al to memory byte [(e/r)bx + unsigned al]
        {
            tracer.Trace( "xlatb [%s + al]\n", mode32 ? "ebx" : "rbx" );
            break;
        }
        case 0xd8:
        {
            uint8_t op1 = get_rip8();
            if ( op1 >= 0xc0 && op1 <= 0xc7 ) // fmul st(0), st(i)
                tracer.Trace( "fadd st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fmul st(0), st(i)
                tracer.Trace( "fmul st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fcom st(0), st(i)
                tracer.Trace( "fcom st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fcomp st(0), st(i)
                tracer.Trace( "fcomp st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xe0 && op1 <= 0xe7 ) // fsub st(0), st(i)
                tracer.Trace( "fsub st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xe8 && op1 <= 0xef ) // fsubr st(0), st(i)
                tracer.Trace( "fsubr st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xf0 && op1 <= 0xf7 ) // fdiv st(0), st(i)
                tracer.Trace( "fdiv st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xf8 && op1 <= 0xff ) // fdivr st(0), st(i)
                tracer.Trace( "fdivr st(0), st(%u)\n", op1 & 7 );
            else
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fadd m32fp
                    tracer.Trace( "fadd %s  # m32fp\n", rm_string( 4, true ) );
                else if ( 1 == _reg ) // fmul m32fp
                    tracer.Trace( "fmul %s  # m32fp\n", rm_string( 4, true ) );
                else if ( 2 == _reg ) // fcom m32fp
                    tracer.Trace( "fcom %s  # m32fp\n", rm_string( 8 ) );
                else if ( 3 == _reg ) // fcomp m32fp
                    tracer.Trace( "fcomp %s  # m32fp\n", rm_string( 8 ) );
                else if ( 4 == _reg ) // fsub m32fp
                    tracer.Trace( "fsub %s  # m32fp\n", rm_string( 4, true ) );
                else if ( 5 == _reg ) // fsubr m32fp
                    tracer.Trace( "fsubr %s  # m32fp\n", rm_string( 4, true ) );
                else if ( 6 == _reg ) // fdiv m32fp
                    tracer.Trace( "fdiv %s  # m32fp\n", rm_string( 4, true ) );
                else if ( 7 == _reg ) // fdivr m32fp
                    tracer.Trace( "fdivr %s  # m32fp\n", rm_string( 4, true ) );
                else
                    unhandled();
            }
            break;
        }
        case 0xd9:
        {
            uint8_t op1 = get_rip8();
            if ( op1 >= 0xc0 && op1 <= 0xc7 )
                tracer.Trace( "fld st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xc8 && op1 <= 0xcf )
                tracer.Trace( "fxch st(%u)\n", ( op1 & 7 ) % _countof( fregs ) );
            else if ( 0xd0 == op1 )
                tracer.Trace( "fnop\n" );
            else if ( op1 >= 0xd8 && op1 <= 0xdf )
                tracer.Trace( "fstp1 st(%u)\n", op1 & 7 );
            else if ( 0xe0 == op1 )
                tracer.Trace( "fchs\n" );
            else if ( 0xe1 == op1 )
                tracer.Trace( "fabs\n" );
            else if ( 0xe4 == op1 )
                tracer.Trace( "ftst\n" );
            else if ( 0xe5 == op1 )
                tracer.Trace( "fxam\n" );
            else if ( op1 >= 0xe8 && op1 <= 0xee )
                tracer.Trace( "%s  # %lf\n", float_d9_e8[ op1 & 7 ], float_d9_e8_constants[ op1 & 7 ] );
            else if ( op1 >= 0xf0 && op1 <= 0xf7 )
                tracer.Trace( "%s\n", float_d9_f0[ op1 & 7 ] );
            else if ( op1 >= 0xf8 && op1 <= 0xff )
                tracer.Trace( "%s\n", float_d9_f8[ op1 & 7 ] );
            else if ( op1 >= 0xc0 )
                unhandled();
            else
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fld m32fp. pushes m32fp onto the fpu register stack
                    tracer.Trace( "fld %s  # m32fp\n", rm_string( 4 ) );
                else if ( 2 == _reg ) // fst m32fp copy st to m32fp
                    tracer.Trace( "fst %s  # m32fp\n", rm_string( 4 ) );
                else if ( 3 == _reg ) // fstp m32fp copy st to m32fp and pop register stack
                    tracer.Trace( "fstp %s  # m32fp\n", rm_string( 4 ) );
                else if ( 4 == _reg ) // fldenv   load x87 fpu environment from a memory location
                    tracer.Trace( "fldenv %s\n", rm_string( 8 ) );
                else if ( 5 == _reg ) // fldcw  load fpu control word from m2byte
                    tracer.Trace( "fldcw %s  # current %#04x, new %#04x\n", rm_string( 2 ), x87_fpu_control_word, get_rm16() );
                else if ( 6 == _reg ) // fnstenv m14/28byte  stores fpu status info in mrmory
                    tracer.Trace( "fnstenv %s\n", rm_string( 8 ) );
                else if ( 7 == _reg ) // fnstcw m2byte. store fpu control word to m2byte
                    tracer.Trace( "fnstcw %s\n", rm_string( 8 ) );
                else
                    unhandled();
            }
            break;
        }
        case 0xda:
        {
            uint8_t op1 = get_rip8();
            if ( op1 >= 0xc0 && op1 <= 0xc7 ) // move if below
                tracer.Trace( "fcmovb st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xc8 && op1 <= 0xcf ) // move if equal
                tracer.Trace( "fcmove st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // move if below or equal
                tracer.Trace( "fcmovbe st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xd8 && op1 <= 0xdf ) // move if unordered
                tracer.Trace( "fcmovu st(0), st(%u)\n", op1 & 7 );
            else if ( 0xe9 == op1 ) // fucompp. compare st(0) with st(1) and pop register stack twice
                tracer.Trace( "fucompp\n" );
            else if ( op1 >= 0xc0 )
                unhandled();
            else
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fiadd m32int  add m32int to st(0) and store in st(0)
                    tracer.Trace( "fiadd %d  # m32int\n", get_rm32() );
                else if ( 1 == _reg ) // fimul m32int  multiply st(0) by m32int and store in st(0)
                    tracer.Trace( "fimul %d  # m32int\n", get_rm32() );
                else if ( 2 == _reg ) // ficom m32int  compare st(0) with m32int
                    tracer.Trace( "ficom %d  # m32int\n", get_rm32() );
                else if ( 3 == _reg ) // ficomp m32int  compare st(0) with m32int and pop
                    tracer.Trace( "ficomp %d  # m32int\n", get_rm32() );
                else if ( 4 == _reg ) // fisub m32int  subtract m32int from st(0) and store in st(0)
                    tracer.Trace( "fisub %d  # m32int\n", get_rm32() );
                else if ( 5 == _reg ) // fisubr m32int  subtract st(0) from m32int and store in st(0)
                    tracer.Trace( "fisubr %d  # m32int\n", get_rm32() );
                else if ( 6 == _reg ) // fidiv m32int  divide st(0) by m32int and store in st(0)
                    tracer.Trace( "fidiv %d  # m32int\n", get_rm32() );
                else if ( 7 == _reg ) // fidivr m32int  divide m32int by st(0) and store in st(0)
                    tracer.Trace( "fidivr %d  # m32int\n", get_rm32() );
                else
                    unhandled();
            }
            break;
        }
        case 0xdb:
        {
            uint8_t op1 = get_rip8();
            if ( op1 >= 0xc0 && op1 <= 0xc7 ) // move if not below
                tracer.Trace( "fcmovnb st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xc8 && op1 <= 0xcf ) // move if not equal
                tracer.Trace( "fcmovne st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // move if not below or equal
                tracer.Trace( "fcmovnbe st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xd8 && op1 <= 0xdf ) // move if not unordered
                tracer.Trace( "fcmovnu st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xf0 && op1 <= 0xf7 ) // fcomi st, st(i)  compare st(0) with st(i) and set status flags
                tracer.Trace( "fcomi st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xe8 && op1 <= 0xef ) // fucomi st, st(i)
                tracer.Trace( "fucomi st(0), st(%u)\n", op1 & 7 );
            else if ( 0xe2 == op1 ) // fnclex
                tracer.Trace( "fnclex\n" );
            else if ( 0xe3 == op1 ) // fninit
                tracer.Trace( "fninit\n" );
            else if ( 0xe0 == op1 )
                tracer.Trace( "feni  # ignored\n" );
            else if ( 0xe1 == op1 )
                tracer.Trace( "fdisi  # ignored\n" );
            else if ( 0xe4 == op1 )
                tracer.Trace( "fsetpm  # ignored\n" );
            else if ( op1 >= 0xc0 )
                unhandled();
            else
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fild m32int
                    tracer.Trace( "fild %s  # m32int\n", rm_string( 4 ) );
                else if ( 1 == _reg ) // fisttp m32int   store st(0) in m32int with truncation
                    tracer.Trace( "fisttp %s  # m32int\n", rm_string( 4 ) );
                else if ( 2 == _reg ) // fist m32int   store st(0) in m32int
                    tracer.Trace( "fist %s  # m32int\n", rm_string( 4 ) );
                else if ( 3 == _reg ) // fistp m32int
                    tracer.Trace( "fistp %s  # m32int\n", rm_string( 4 ) );
                else if ( 5 == _reg ) // fld m80fp push m80fp onto the fpu register stack
                    tracer.Trace( "fld %s  # push m80fp\n", rm_string( 8 ) );
                else if ( 7 == _reg ) // fstp m80fp   copy top of stack to m80fp and pop it
                    tracer.Trace( "fstp %s  # m80fp\n", rm_string( 8 ) );
                else
                    unhandled();
            }
            break;
        }
        case 0xdc:
        {
            uint8_t op1 = get_rip8();
            if ( op1 >= 0xe0 && op1 <= 0xe7 ) // fsubr st(i), st(0)
                tracer.Trace( "fsubr st(%u), st(0)\n", op1 & 7 );
            else if ( op1 >= 0xe8 && op1 <= 0xef ) // fsub st(i), st(0)
                tracer.Trace( "fsub st(%u), st(0)\n", op1 & 7 );
            else if ( op1 >= 0xc0 && op1 <= 0xc7 ) // fadd st(i), st(0)
                tracer.Trace( "fadd st(%u), st(0)\n", op1 & 7 );
            else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fmul st(i), st(0)
                tracer.Trace( "fmul st(%u), st(0)\n", op1 & 7 );
            else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fcom2 st(i)
                tracer.Trace( "fcom2 st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fcomp3 st(i)
                tracer.Trace( "fcomp3 st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xf0 && op1 <= 0xf7 ) // fdivr st(i), st(0)
                tracer.Trace( "fdivr st(%u), st(0)\n", op1 & 7 );
            else if ( op1 >= 0xf8 && op1 <= 0xff ) // fdiv st(i), st(0)
                tracer.Trace( "fdiv st(%u), st(0)\n", op1 & 7 );
            else
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fadd m64fp
                    tracer.Trace( "fadd %s  # m64fp\n", rm_string( 8 ) );
                else if ( 1 == _reg ) // fmul m64fp
                    tracer.Trace( "fmul %s  # m64fp\n", rm_string( 8 ) );
                else if ( 2 == _reg ) // fcom m64fp
                    tracer.Trace( "fcom %s  # m64fp\n", rm_string( 8 ) );
                else if ( 3 == _reg ) // fcomp m64fp
                    tracer.Trace( "fcomp %s  # m64fp\n", rm_string( 8 ) );
                else if ( 4 == _reg ) // fsub m64fp
                    tracer.Trace( "fsub %s  # m64fp\n", rm_string( 8 ) );
                else if ( 5 == _reg ) // fsubr m64fp
                    tracer.Trace( "fsubr %s  # m64fp\n", rm_string( 8 ) );
                else if ( 6 == _reg ) // fdiv m64fp
                    tracer.Trace( "fdiv %s  # m64fp\n", rm_string( 8 ) );
                else if ( 7 == _reg ) // fdivr m64fp
                    tracer.Trace( "fdivr %s  # m64fp\n", rm_string( 8 ) );
                else
                    unhandled();
            }
            break;
        }
        case 0xdd:
        {
            uint8_t op1 = get_rip8();
            if ( op1 >= 0xc0 && op1 <= 0xc7 ) // ffree st(i)
                tracer.Trace( "ffree st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fxch4 st(i)
                tracer.Trace( "fxch4 st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fst st(i)
                tracer.Trace( "fst st(%u), st(0)\n", op1 & 7 );
            else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fstp st(i)
                tracer.Trace( "fstp st(%u), st(0)\n", op1 & 7 );
            else if ( op1 >= 0xe0 && op1 <= 0xe7 ) // fucom st(i).  compare st(0) with st(i)
                tracer.Trace( "fucom st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xe8 && op1 <= 0xef ) // fucomp st(i).  compare st(0) with st(i) and pop
                tracer.Trace( "fucomp st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xc0 )
                unhandled();
            else
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fld m64fp. convert then push double on the fp stack
                    tracer.Trace( "fld %s\n", rm_string( 8 ) );
                else if ( 1 == _reg ) // fisttp m64int   store st(0) in m64int with truncation
                    tracer.Trace( "fisttp %s  # m64int\n", rm_string( 8 ) );
                else if ( 2 == _reg ) // fst m64fp   copy st(0) to m64fp
                    tracer.Trace( "fst %s\n", rm_string( 8 ) );
                else if ( 3 == _reg ) // fstp m64fp  copy st(0) to m64fp and pop register stack
                    tracer.Trace( "fstp %s\n", rm_string( 8 ) );
                else if ( 4 == _reg ) // frstor m94/108byte  restore fpu state
                    tracer.Trace( "frstor %s\n", rm_string( 8 ) );
                else if ( 6 == _reg ) // fnsave m94/108byte  save fpu state then reinitialize
                    tracer.Trace( "fnsave %s\n", rm_string( 8 ) );
                else if ( 7 == _reg ) // fnstsw m2byte
                    tracer.Trace( "fnstsw %s\n", rm_string( 2 ) );
                else
                    unhandled();
            }
            break;
        }
        case 0xde:
        {
            uint8_t op1 = get_rip8();
            if ( op1 >= 0xe0 && op1 <= 0xe7 ) // fsubrp st(i), st(0)
                tracer.Trace( "fsubrp st(%u), st(0)\n", ( op1 & 7 ) % _countof( fregs ) );
            else if ( op1 >= 0xe8 && op1 <= 0xef ) // fsubp st(i), st(0)
                tracer.Trace( "fsubp st(%u), st(0)\n", ( op1 & 7 ) % _countof( fregs ) );
            else if ( op1 >= 0xc0 && op1 <= 0xc7 ) // faddp st(i), st(0)
                tracer.Trace( "faddp st(%u), st(0)\n", ( op1 & 7 ) % _countof( fregs ) );
            else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fmulp st(i), st(0)
                tracer.Trace( "fmulp st(%u), st(0)\n", ( op1 & 7 ) % _countof( fregs ) );
            else if ( op1 >= 0xf0 && op1 <= 0xf7 ) // fdivrp st(i), st(0)
                tracer.Trace( "fdivrp st(%u), st(0)\n", ( op1 & 7 ) % _countof( fregs ) );
            else if ( op1 >= 0xf8 && op1 <= 0xff ) // fdivp st(i), st(0)
                tracer.Trace( "fdivp st(%u), st(0)\n", ( op1 & 7 ) % _countof( fregs ) );
            else if ( 0xd9 == op1 ) // fcompp  compare st(0) with st(1) and pop register stack twice
                tracer.Trace( "fcompp\n" );
            else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fcomp5 st(i)
                tracer.Trace( "fcomp5 st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xc0 )
                unhandled();
            else
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fiadd m16int   add m16int to st(0) and store in st(0)
                    tracer.Trace( "fiadd %s  # m16int\n", rm_string( 2 ) );
                else if ( 1 == _reg ) // fimul m16int   multiply m16int by st(0) and store in st(0)
                    tracer.Trace( "fimul %s  # m16int\n", rm_string( 2 ) );
                else if ( 2 == _reg ) // ficom m16int  compare st(0) with m16int
                    tracer.Trace( "ficom %d  # m16int\n", get_rm16() );
                else if ( 3 == _reg ) // ficomp m16int  compare st(0) with m16int and pop
                    tracer.Trace( "ficomp %d  # m16int\n", get_rm16() );
                else if ( 4 == _reg ) // fisub m16int  subtract m16int from st(0) and store in st(0)
                    tracer.Trace( "fisub %d  # m16int\n", get_rm16() );
                else if ( 5 == _reg ) // fisubr m16int  subtract st(0) from m16int and store in st(0)
                    tracer.Trace( "fisubr %d  # m16int\n", get_rm16() );
                else if ( 6 == _reg ) // fidiv m16int  divide st(0) by m16int and store in st(0)
                    tracer.Trace( "fidiv %d  # m16int\n", get_rm16() );
                else if ( 7 == _reg ) // fidivr m16int  divide m16int by st(0) and store in st(0)
                    tracer.Trace( "fidivr %d  # m16int\n", get_rm16() );
                else
                    unhandled();
            }
            break;
        }
        case 0xdf:
        {
            uint8_t op1 = get_rip8();
            if ( op1 >= 0xe8 && op1 <= 0xef ) // fucomip st, st(i)
                tracer.Trace( "fucomip st(0), st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xf0 && op1 <= 0xf7 ) // fcomip st(0), st(i)
                tracer.Trace( "fcomip st(0), st(%u)\n", op1 & 7 );
            else if ( 0xe0 == op1 )
                tracer.Trace( "fnstsw ax\n" );
            else if ( op1 >= 0xc0 && op1 <= 0xc7 )
                tracer.Trace( "ffreep st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xc8 && op1 <= 0xcf )
                tracer.Trace( "fxch7 st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xd0 && op1 <= 0xdf )
                tracer.Trace( "fstp%c st(%u)\n", ( op1 >= 0xd8 ) ? '9' : '8', op1 & 7 );
            else if ( op1 >= 0xc0 )
                unhandled();
            else if ( 0 == _prefix.sse2_repeat )
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fild m16int
                    tracer.Trace( "fild %s  # m16int\n", rm_string( 2 ) );
                else if ( 1 == _reg ) // fisttp m16int
                    tracer.Trace( "fisttp %s  # m16int\n", rm_string( 2 ) );
                else if ( 2 == _reg ) // fist m16int   store st(0) in m16int
                    tracer.Trace( "fist %s  # m16int\n", rm_string( 2 ) );
                else if ( 3 == _reg ) // fistp m16int   store st(0) in m16int and pop register stack
                    tracer.Trace( "fistp %s  # m16int\n", rm_string( 2 ) );
                else if ( 4 == _reg ) // fbld m80bcd  load a packed bcd integer from memory to the fpu stack
                    tracer.Trace( "fbld %s #m80bcd\n", rm_string( op_width() ) );
                else if ( 5 == _reg ) // fild m64int   loads signed 64 bit integer converted to a float and pushed to fp stack
                    tracer.Trace( "fild %s  # m64int\n", rm_string( 8 ) );
                else if ( 6 == _reg ) // fbstp m80bcd  store the stack top as a packed bcd integer in memory and pops stack
                    tracer.Trace( "fbstp %s #m80bcd\n", rm_string( op_width() ) );
                else if ( 7 == _reg ) // fistp m64int store st(0) as an m64int and pop fp stack
                    tracer.Trace( "fistp %s\n", rm_string( 8 ) );
                else
                    unhandled();
            }
            else
                unhandled();
            break;
        }
        case 0xe0: // loopne rel8    decrement count, jump short if count != 0 and ZF is false
        case 0xe1: // loope rel8     decrement count, jump short if count != 0 and ZF is true
        case 0xe2: // loop rel8      decrement count, jump short if count != 0
        {
            int8_t rel = get_rip8();
            tracer.Trace( "loop%s %d\n", ( op == 0xe2 ) ? "" : ( op == 0xe1 ) ? "e" : "ne", (int32_t) rel );
            break;
        }
        case 0xe3: // jcxz / jecxz / jrcxz rel8
        {
            int8_t rel = get_rip8();
            const char * name = mode32 ? ( 0x67 == _prefix.address_size ? "jcxz" : "jecxz" )
                                      : ( 0x67 == _prefix.address_size ? "jecxz" : "jrcxz" );
            tracer.Trace( "%s %d\n", name, (int32_t) rel );
            break;
        }
        case 0xe8: // call rel32
        {
            uint32_t imm = get_rip32();
            tracer.Trace( "call %d  # %#llx\n", imm, rip + (int32_t) imm );
            break;
        }
        case 0xe9: // jmp cd  (relative to rip sign-extended 32-bit immediate)
        {
            uint32_t imm = get_rip32();
            tracer.Trace( "jmp %d  # %#llx\n", (int32_t) imm, rip + (int32_t) imm );
            break;
        }
        case 0xeb: // jmp
        {
            int8_t imm = (int8_t) get_rip8();
            tracer.Trace( "jmp %d  # %#llx\n", imm, rip + imm );
            break;
        }
        case 0xf0: // lock
        {
            tracer.Trace( "lock\n" );
            break;
        }
        case 0xf2: case 0xf3:
        {
            tracer.Trace( "repeat/multi-byte/bnd prefix\n" );
            break;
        }
        case 0xf4: // hlt
        {
            tracer.Trace( "hlt  # exit the emulator\n" );
            break;
        }
        case 0xf5: // cmc complement carry flag
        {
            tracer.Trace( "cmc\n" );
            break;
        }
        case 0xf6:
        {
            decode_rm();
            if ( 0 == _reg ) // test r/m8, imm8
                tracer.Trace( "testb %s, %#x\n", rm_string( 1 ), get_rip8() );
            else if ( 2 == _reg ) // not r/m8
                tracer.Trace( "notb %s\n", rm_string( 1 ) );
            else if ( 3 == _reg ) // neg r/m8
                tracer.Trace( "negb %s\n", rm_string( 1 ) );
            else if ( 4 == _reg ) // mul r/m8
                tracer.Trace( "mulb %s\n", rm_string( 1 ) );
            else if ( 5 == _reg ) // imulb r/m8
                tracer.Trace( "imulb %s\n", rm_string( 1 ) );
            else if ( 6 == _reg ) // div r/m8
                tracer.Trace( "divb %s\n", rm_string( 1 ) );
            else if ( 7 == _reg ) // div r/m8
                tracer.Trace( "idivb %s\n", rm_string( 1 ) );
            else
                unhandled();
            break;
        }
        case 0xf7:
        {
            decode_rm();
            if ( 0 == _reg ) // test r/m16, imm16   test r/m32, imm32    test r/m64, se( imm32 )
            {
                if ( 0x66 == _prefix.size )
                    tracer.Trace( "testw %s, %#x\n", rm_string( 2 ), get_rip16() );
                else if ( _rex.W )
                    tracer.Trace( "testq %s, %#llx\n", rm_string( 8 ), (int64_t) (int32_t) get_rip32() );
                else
                    tracer.Trace( "testd %s, %#x\n", rm_string( 4 ), get_rip32() );
            }
            else if ( 2 == _reg )
                tracer.Trace( "not %s\n", rm_string( op_width() ) );
            else if ( 3 == _reg )
            {
                if ( 0x66 == _prefix.size )
                    tracer.Trace( "negw %s\n", rm_string( 2 ) );
                else if ( _rex.W )
                    tracer.Trace( "negq %s\n", rm_string( 8 ) );
                else
                    tracer.Trace( "negd %s\n", rm_string( 4 ) );
            }
            else if ( 4 == _reg )
                tracer.Trace( "mul %s\n", rm_string( op_width() ) );
            else if ( 5 == _reg )
                tracer.Trace( "imul %s\n", rm_string( op_width() ) );
            else if ( 6 == _reg )
                tracer.Trace( "div %s\n", rm_string( op_width() ) );
            else if ( 7 == _reg )
                tracer.Trace( "idiv %s\n", rm_string( op_width() ) );
            else
                unhandled();
            break;
        }
        case 0xf8: // clc
        {
            tracer.Trace( "clc\n" );
            break;
        }
        case 0xf9: // stc
        {
            tracer.Trace( "stc\n" );
            break;
        }
        case 0xfa: // cli
        {
            tracer.Trace( "cli\n" );
            break;
        }
        case 0xfb: // sti
        {
            tracer.Trace( "sti\n" );
            break;
        }
        case 0xfc: // cld
        {
            tracer.Trace( "cld\n" );
            break;
        }
        case 0xfd: // std
        {
            tracer.Trace( "std\n" );
            break;
        }
        case 0xfe:
        {
            decode_rm();
            switch( _reg )
            {
                case 0: // inc r/m8
                {
                    tracer.Trace( "inc %s\n", rm_string( 1 ) );
                    break;
                }
                case 1: // dec r/m8
                {
                    tracer.Trace( "dec %s\n", rm_string( 1 ) );
                    break;
                }
                default: unhandled();
            }
            break;
        }
        case 0xff:
        {
            decode_rm();
            switch( _reg )
            {
                case 0: // inc r/m
                {
                    tracer.Trace( "inc %s\n", rm_string( op_width() ) );
                    break;
                }
                case 1: // dec r/m
                {
                    tracer.Trace( "dec %s\n", rm_string( op_width() ) );
                    break;
                }
                case 4: // jmp
                {
                    tracer.Trace( "jmp %s\n", rm_string( 8 ) );
                    break;
                }
                case 2: // call
                {
                    tracer.Trace( "call %s\n", rm_string( 8 ) );
                    break;
                }
                case 3: // call
                    unhandled();
                case 5: // jmp
                    unhandled();
                case 6: // push
                {
                    tracer.Trace( "push %s\n", rm_string( op_width_def64() ) );
                    break;
                }
                default: unhandled();
            }
            break;
        }
        default:
            unhandled();
    }

    rip = rip_save;
    clear_decoding();
    _prefix = prefix_save;
} //trace_state

not_inlined void x64::force_trace_xreg( uint32_t i)
{
    tracer.Trace( "    xmm%u: ", i );
    tracer.TraceBinaryData( (uint8_t *) & xregs[ i ], 16, 4 );
} //force_trace_xreg

not_inlined void x64::force_trace_xregs()
{
    for ( uint32_t i = 0; i < _countof( xregs ); i++ )
        if ( ( 0 != xregs[ i ].get64( 0 ) ) || ( 0 != xregs[ i ].get64( 1 ) ) )
            force_trace_xreg( i );
} //trace_xregs

void x64::trace_xreg( uint32_t i )
{
    if ( !tracer.IsEnabled() ) // can happen when an app enables instruction tracing via a syscall but overall tracing is turned off.
        return;

    if ( ! ( g_State & stateTraceInstructions ) )
        return;

    force_trace_xreg( i );
} //trace_xreg

void x64::trace_xregs()
{
    if ( !tracer.IsEnabled() ) // can happen when an app enables instruction tracing via a syscall but overall tracing is turned off.
        return;

    if ( ! ( g_State & stateTraceInstructions ) )
        return;

    force_trace_xregs();
} //trace_xregs

void x64::trace_fregs()
{
    if ( !tracer.IsEnabled() ) // can happen when an app enables instruction tracing via a syscall but overall tracing is turned off.
        return;

    if ( ! ( g_State & stateTraceInstructions ) )
        return;

    for ( uint8_t spot = 0; spot < _countof( fregs ); spot++ )
    {
        uint32_t offset = ( spot + fp_sp ) % _countof( fregs );
        tracer.Trace( " f%u:%13.6lf", offset, (double) fregs[ offset ].getd() ); // msft C runtime can't trace 80-bit long double
    }

    tracer.Trace( "\n" );

#if 0
    for ( uint8_t spot = 0; spot < _countof( fregs ); spot++ )
    {
        uint32_t offset = ( spot + fp_sp ) % _countof( fregs );
        static uint8_t ten_zeroes[10] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        if ( memcmp( fregs[ offset ].get_bytes(), ten_zeroes, 10 ) )
        {
            tracer.Trace( "  freg %u:  ", offset );
            tracer.TraceBinaryData( (uint8_t *) fregs[ offset ].get_bytes(), 10, 5 );
        }
    }
#endif
} //trace_fregs

#define ROUNDING_MODE_NEAREST  0
#define ROUNDING_MODE_FLOOR    1
#define ROUNDING_MODE_CEILING  2
#define ROUNDING_MODE_TRUNCATE 3

// x86 nearest rounding breaks exact halfway ties toward the even integer.
// Compute it explicitly: nearbyint() would use the host's current rounding mode,
// which can differ from MXCSR when an x86 guest changes its x87 control word.
template <typename T> T round_nearest_even( T d )
{
    T magnitude = std::fabs( d );
    T integral = std::floor( magnitude );
    T fraction = magnitude - integral;
    if ( fraction > (T) 0.5 || ( fraction == (T) 0.5 && std::fmod( integral, (T) 2 ) != 0 ) )
        integral += 1;
    return signbit( d ) ? -integral : integral; // preserve negative zero
} //round_nearest_even

double round_double_from_double( double d, uint8_t rm )
{
    if ( my_isnan( d ) || isinf( d ) )
        return d;

    if ( ROUNDING_MODE_NEAREST == rm ) // nearest
        return round_nearest_even( d );
    if ( ROUNDING_MODE_FLOOR == rm ) // towards -infinity
        return floor( d );
    if ( ROUNDING_MODE_CEILING == rm ) // towards +infinity
        return ceil( d );

    assert( ROUNDING_MODE_TRUNCATE == rm );
    return trunc( d ); // towards 0 (truncate)
} //round_double_from_double

template <typename T> T round_i_from_double( double d, uint8_t rm )
{
    #if !defined( __ARM_32BIT_STATE )
    static_assert(std::is_integral<T>::value, "Type must be an integral type.");
    #endif
    static_assert(std::is_signed<T>::value, "Type must be a signed type.");

    d = round_double_from_double( d, rm );
    using UnsignedT = typename std::make_unsigned<T>::type;
    const T indefinite = static_cast<T>( UnsignedT( 1 ) << (sizeof( T ) * 8 - 1 ) );

    if ( my_isnan( d ) || isinf( d ) )
        return indefinite;

    if ( d >= -(double) std::numeric_limits<T>::min() ) // 2^(bits-1). (double) max() rounds up to it for int64_t
        return indefinite;

    if ( d < (double) std::numeric_limits<T>::min() )
        return indefinite;

    return (T) d;
} //round_i_from_double

#if NATIVE_X87_LONG_DOUBLE

    long double round_ldouble_from_ldouble( long double d, uint8_t rm )
    {
        // Use x87 rounding directly so 80-bit values keep their precision.
        // The requested mode can differ from the current CW (e.g. FPREM1).
        uint16_t saved_cw;
        __asm__ __volatile__( "fnstcw %0" : "=m"( saved_cw ) );
        uint16_t cw = ( saved_cw & ~0xc00 ) | ( (uint16_t) rm << 10 );
        long double result;
        __asm__ __volatile__( "fldcw %2; frndint; fldcw %3"
                              : "=t"( result ) : "0"( d ), "m"( cw ), "m"( saved_cw ) );
        return result;
    } //round_ldouble_from_ldouble

#endif //NATIVE_X87_LONG_DOUBLE

void x64::push_fp( float80_t f80 )
{
    x87_fpu_status_word &= ~0x200; // C1 reports a stack overflow, which isn't emulated
    if ( 0 == fp_sp )
        fp_sp = _countof( fregs ) - 1;
    else
        fp_sp--;

    fregs[ fp_sp ] = f80;
    fp_tag_empty &= (uint8_t) ~( 1 << fp_sp );
    trace_fregs();
} //push_fp

void x64::push_fp( double val )
{
    float80_t x;
    x.setd( val );
    push_fp( x );
} //push_fp

float80_t x64::pop_fp()
{
    uint8_t location = fp_sp;
    fp_tag_empty |= (uint8_t) ( 1 << location );
    fp_sp = ( fp_sp + 1 ) % _countof( fregs );
    trace_fregs();
    return fregs[ location ];
} //pop_fp

float80_t x64::peek_fp( uint8_t offset )
{
    return fregs[ ( offset + fp_sp ) % _countof( fregs ) ];
} //peek_fp

void x64::poke_fp( uint8_t offset, float80_t f80 )
{
    uint8_t location = ( offset + fp_sp ) % _countof( fregs );
    fregs[ location ] = f80;
    fp_tag_empty &= (uint8_t) ~( 1 << location ); // storing to a register makes it valid
    trace_fregs();
} //poke_fp

void x64::x87_set_empty( uint8_t offset, bool empty )
{
    uint8_t mask = (uint8_t) ( 1 << ( ( offset + fp_sp ) % _countof( fregs ) ) );
    if ( empty )
        fp_tag_empty |= mask;
    else
        fp_tag_empty &= (uint8_t) ~mask;
} //x87_set_empty

template <typename T> T absolute_difference( T a, T b )
{
    if ( a > b )
        return a - b;
    return b - a;
} //absolute_difference

template <typename T> T subtract_and_saturate_unsigned( T a, T b )
{
    if ( a >= b )
        return a - b;
    return 0;
} //subtract_and_saturate_unsigned

template <typename T> T saturate( int32_t x ) // clamp a sum or difference of two 8 or 16-bit values to T's range
{
    if ( x < (int32_t) std::numeric_limits<T>::min() )
        return std::numeric_limits<T>::min();
    if ( x > (int32_t) std::numeric_limits<T>::max() )
        return std::numeric_limits<T>::max();
    return (T) x;
} //saturate

template <typename T> bool get_bit( T x, uint8_t bit_number )
{
    assert( bit_number < ( 8 * sizeof( T ) ) );
    return ( ( x >> bit_number ) & 1 );
} //get_bit

template <typename T> T gen_bitmask( T n )
{
    if ( 0 == n )
        return 0;

    return ( ~ (T) 0 ) >> ( ( 8 * sizeof( T ) ) - n );
} //gen_bitmask

void x64::op_stos( uint8_t width )
{
    uint64_t address = mode32 ? ( 0x67 == _prefix.address_size ? regs[ rdi ].w : regs[ rdi ].d )
                              : ( 0x67 == _prefix.address_size ? regs[ rdi ].d : regs[ rdi ].q );

    if ( 1 == width )
        setui8( address, regs[ rax ].b );
    else if ( 2 == width )
        setui16( address, regs[ rax ].w );
    else if ( 4 == width )
        setui32( address, regs[ rax ].d );
    else if ( 8 == width )
        setui64( address, regs[ rax ].q );
    else
        unhandled();

    int64_t adjustment = flag_d() ? -(int64_t) width : width;
    if ( mode32 )
    {
        if ( 0x67 == _prefix.address_size )
            regs[ rdi ].w = (uint16_t) ( regs[ rdi ].w + adjustment );
        else
            regs[ rdi ].d = (uint32_t) ( regs[ rdi ].d + adjustment );
    }
    else if ( 0x67 == _prefix.address_size )
        regs[ rdi ].q = (uint32_t) ( regs[ rdi ].d + adjustment ); // zero-extend
    else
        regs[ rdi ].q += adjustment;
} //op_stos

void x64::op_lods( uint8_t width )
{
    uint64_t address = mode32 ? ( 0x67 == _prefix.address_size ? regs[ rsi ].w : regs[ rsi ].d )
                              : ( 0x67 == _prefix.address_size ? regs[ rsi ].d : regs[ rsi ].q );

    if ( 1 == width )
        regs[ rax ].b = getui8( address );
    else if ( 2 == width )
        regs[ rax ].w = getui16( address );
    else if ( 4 == width )
        regs[ rax ].q = getui32( address ); // zero-extend
    else if ( 8 == width )
        regs[ rax ].q = getui64( address );
    else
        unhandled();

    int64_t adjustment = flag_d() ? -(int64_t) width : width;
    if ( mode32 )
    {
        if ( 0x67 == _prefix.address_size )
            regs[ rsi ].w = (uint16_t) ( regs[ rsi ].w + adjustment );
        else
            regs[ rsi ].d = (uint32_t) ( regs[ rsi ].d + adjustment );
    }
    else if ( 0x67 == _prefix.address_size )
        regs[ rsi ].q = (uint32_t) ( regs[ rsi ].d + adjustment ); // zero-extend
    else
        regs[ rsi ].q += adjustment;
} //op_lods

void x64::op_movs( uint8_t width )
{
    uint64_t source = mode32 ? ( 0x67 == _prefix.address_size ? regs[ rsi ].w : regs[ rsi ].d )
                             : ( 0x67 == _prefix.address_size ? regs[ rsi ].d : regs[ rsi ].q );
    uint64_t destination = mode32 ? ( 0x67 == _prefix.address_size ? regs[ rdi ].w : regs[ rdi ].d )
                                  : ( 0x67 == _prefix.address_size ? regs[ rdi ].d : regs[ rdi ].q );

    if ( 1 == width )
        setui8( destination, getui8( source ) );
    else if ( 2 == width )
        setui16( destination, getui16( source ) );
    else if ( 4 == width )
        setui32( destination, getui32( source ) );
    else if ( 8 == width )
        setui64( destination, getui64( source ) );
    else
        unhandled();

    int64_t adjustment = flag_d() ? -(int64_t) width : width;
    if ( mode32 )
    {
        if ( 0x67 == _prefix.address_size )
        {
            regs[ rsi ].w = (uint16_t) ( regs[ rsi ].w + adjustment );
            regs[ rdi ].w = (uint16_t) ( regs[ rdi ].w + adjustment );
        }
        else
        {
            regs[ rsi ].d = (uint32_t) ( regs[ rsi ].d + adjustment );
            regs[ rdi ].d = (uint32_t) ( regs[ rdi ].d + adjustment );
        }
    }
    else if ( 0x67 == _prefix.address_size )
    {
        regs[ rsi ].q = (uint32_t) ( regs[ rsi ].d + adjustment ); // zero-extend
        regs[ rdi ].q = (uint32_t) ( regs[ rdi ].d + adjustment );
    }
    else
    {
        regs[ rsi ].q += adjustment;
        regs[ rdi ].q += adjustment;
    }
} //op_movs

void x64::op_cmps( uint8_t width )
{
    uint64_t source = mode32 ? ( 0x67 == _prefix.address_size ? regs[ rsi ].w : regs[ rsi ].d )
                             : ( 0x67 == _prefix.address_size ? regs[ rsi ].d : regs[ rsi ].q );
    uint64_t destination = mode32 ? ( 0x67 == _prefix.address_size ? regs[ rdi ].w : regs[ rdi ].d )
                                  : ( 0x67 == _prefix.address_size ? regs[ rdi ].d : regs[ rdi ].q );

    if ( 1 == width )
        op_sub( getui8( source ), getui8( destination ) );
    else if ( 2 == width )
        op_sub( getui16( source ), getui16( destination ) );
    else if ( 4 == width )
        op_sub( getui32( source ), getui32( destination ) );
    else if ( 8 == width )
        op_sub( getui64( source ), getui64( destination ) );
    else
        unhandled();

    int64_t adjustment = flag_d() ? -(int64_t) width : width;
    if ( mode32 )
    {
        if ( 0x67 == _prefix.address_size )
        {
            regs[ rsi ].w = (uint16_t) ( regs[ rsi ].w + adjustment );
            regs[ rdi ].w = (uint16_t) ( regs[ rdi ].w + adjustment );
        }
        else
        {
            regs[ rsi ].d = (uint32_t) ( regs[ rsi ].d + adjustment );
            regs[ rdi ].d = (uint32_t) ( regs[ rdi ].d + adjustment );
        }
    }
    else if ( 0x67 == _prefix.address_size )
    {
        regs[ rsi ].q = (uint32_t) ( regs[ rsi ].d + adjustment ); // zero-extend
        regs[ rdi ].q = (uint32_t) ( regs[ rdi ].d + adjustment );
    }
    else
    {
        regs[ rsi ].q += adjustment;
        regs[ rdi ].q += adjustment;
    }
} //op_cmps

void x64::op_scas( uint8_t width )
{
    uint64_t address = mode32 ? ( 0x67 == _prefix.address_size ? regs[ rdi ].w : regs[ rdi ].d )
                              : ( 0x67 == _prefix.address_size ? regs[ rdi ].d : regs[ rdi ].q );

    if ( 1 == width )
        op_sub( regs[ rax ].b, getui8( address ) );
    else if ( 2 == width )
        op_sub( regs[ rax ].w, getui16( address ) );
    else if ( 4 == width )
        op_sub( regs[ rax ].d, getui32( address ) );
    else if ( 8 == width )
        op_sub( regs[ rax ].q, getui64( address ) );
    else
        unhandled();

    int64_t adjustment = flag_d() ? -(int64_t) width : width;
    if ( mode32 )
    {
        if ( 0x67 == _prefix.address_size )
            regs[ rdi ].w = (uint16_t) ( regs[ rdi ].w + adjustment );
        else
            regs[ rdi ].d = (uint32_t) ( regs[ rdi ].d + adjustment );
    }
    else if ( 0x67 == _prefix.address_size )
        regs[ rdi ].q = (uint32_t) ( regs[ rdi ].d + adjustment ); // zero-extend
    else
        regs[ rdi ].q += adjustment;
} //op_scas

template <typename T> T x64::op_sub( T a, T b, bool borrow )
{
#if !defined(__APPLE__) && !defined(__mc68000__) && !defined( __ARM_32BIT_STATE )
    static_assert( std::is_unsigned<T>::value, "Template parameter must be an unsigned type." );
#endif
    T result = a - b - (T) borrow;
    uint64_t flags = psz_flags( result );
    if ( ( a < b ) || ( ( a - b ) < (T) borrow ) ) // borrow if a < (b + borrow).
        flags |= 1;
    // Overflow: the operands' signs differ and the result's sign differs from a's.
    if ( highest_bit( (T) ( ( a ^ b ) & ( a ^ result ) ) ) )
        flags |= 0x800;
    flags |= ( a ^ b ^ result ) & 0x10; // auxiliary carry: borrow out of bit 3
    rflags = ( rflags & ~(uint64_t) 0x8d5 ) | flags;
    return result;
} //op_sub

template <typename T> T x64::op_add( T a, T b, bool carry )
{
#if !defined(__APPLE__) && !defined(__mc68000__) && !defined( __ARM_32BIT_STATE )
    static_assert( std::is_unsigned<T>::value, "Template parameter must be an unsigned type." );
#endif
    T result = a + b + (T) carry;
    uint64_t flags = psz_flags( result );
    if ( ( result < a ) || ( carry && ( result == a ) ) ) // carry out of the top bit
        flags |= 1;
    // Overflow: the operands' signs match and the result's sign differs.
    if ( highest_bit( (T) ( ~( a ^ b ) & ( a ^ result ) ) ) )
        flags |= 0x800;
    flags |= ( a ^ b ^ result ) & 0x10; // auxiliary carry: carry out of bit 3
    rflags = ( rflags & ~(uint64_t) 0x8d5 ) | flags;
    return result;
} //op_add

template <typename T> T x64::op_xor( T a, T b )
{
    a ^= b;
    rflags = ( rflags & ~(uint64_t) 0x8d5 ) | psz_flags( a ); // A is undefined. clear it like QEMU does
    return a;
} //op_xor

template <typename T> T x64::op_and( T a, T b )
{
    a &= b;
    rflags = ( rflags & ~(uint64_t) 0x8d5 ) | psz_flags( a ); // A is undefined. clear it like QEMU does
    return a;
} //op_and

template <typename T> T x64::op_or( T a, T b )
{
    a |= b;
    rflags = ( rflags & ~(uint64_t) 0x8d5 ) | psz_flags( a ); // A is undefined. clear it like QEMU does
    return a;
} //op_or

template <typename T> X64_DISPATCH_HELPER void x64::do_math( uint8_t math, T * pdst, T src )
{
#if !defined(__APPLE__) && !defined(__mc68000__) && !defined( __ARM_32BIT_STATE )
    static_assert(std::is_unsigned<T>::value, "Template parameter must be an unsigned type.");
#endif
    assert( math <= 7 );
    switch ( math )
    {
        case 0: *pdst = op_add( *pdst, src ); break;
        case 1: *pdst = op_or( *pdst, src ); break;
        case 2: *pdst = op_add( *pdst, src, flag_c() ); break;
        case 3: *pdst = op_sub( *pdst, src, flag_c() ); break;
        case 4: *pdst = op_and( *pdst, src ); break;
        case 5: *pdst = op_sub( *pdst, src ); break;
        case 6: *pdst = op_xor( *pdst, src ); break;
        default: op_sub( *pdst, src ); break; // 7 is cmp. ignore the result.
    }
} //do_math

void x64::op_btX( uint8_t op )
{
    // bt=0xa3, bts=0xab, btr=0xb3, btc=0xbb
    assert( ( 0xa3 == op ) || ( 0xab == op ) || ( 0xb3 == op ) || ( 0xbb == op ) );

    if ( 0 != _prefix.sse2_repeat )
        unhandled();

    decode_rm();

    if ( _mod < 3 )
    {
        // Memory: always byte-granular; byte offset sign-extends per operand size
        int64_t bit_offset = _rex.W               ? (int64_t) regs[ _reg ].q >> 3
                           : 0x66 == _prefix.size ? (int16_t) regs[ _reg ].w >> 3
                                                  : (int32_t) regs[ _reg ].d >> 3;
        uint64_t addr = effective_address() + bit_offset;
        uint8_t bitmask = 1u << ( regs[ _reg ].q & 7 );
        uint8_t val = getui8( addr );
        setflag_c( val & bitmask );
        if ( 0xab == op )
            setui8( addr, val | bitmask );   // bts set
        else if ( 0xb3 == op )
            setui8( addr, val & ~bitmask );  // btr reset
        else if ( 0xbb == op )
            setui8( addr, val ^ bitmask );   // btc complement
    }
    else if ( _rex.W )
    {
        uint64_t bitmask = 1ull << ( regs[ _reg ].q & 0x3f );
        uint64_t val = get_rm64();
        setflag_c( val & bitmask );
        if ( 0xab == op )
            set_rm64( val | bitmask );   // bts
        else if ( 0xb3 == op )
            set_rm64( val & ~bitmask );  // btr
        else if ( 0xbb == op )
            set_rm64( val ^ bitmask );   // btc
    }
    else if ( 0x66 == _prefix.size )
    {
        uint16_t bitmask = 1u << ( regs[ _reg ].w & 0xf );
        uint16_t val = get_rm16();
        setflag_c( val & bitmask );
        if ( 0xab == op )
            set_rm16( val | bitmask );   // bts
        else if ( 0xb3 == op )
            set_rm16( val & ~bitmask );  // btr
        else if ( 0xbb == op )
            set_rm16( val ^ bitmask );   // btc
    }
    else
    {
        uint32_t bitmask = 1u << ( regs[ _reg ].d & 0x1f );
        uint32_t val = get_rm32();
        setflag_c( val & bitmask );
        if ( 0xab == op )
            set_rm32( val | bitmask );   // bts
        else if ( 0xb3 == op )
            set_rm32( val & ~bitmask );  // btr
        else if ( 0xbb == op )
            set_rm32( val ^ bitmask );   // btc
    }
} //op_btX

template <typename T> void x64::op_rol( T * pval, uint8_t shift )
{
    assert( 0 != shift );
    T original = *pval;
    const size_t remaining = ( sizeof( T ) * 8 ) - shift;
    T result = ( original << shift ) | ( original >> remaining );
    setflag_c( ( original >> remaining ) & 1 );
    *pval = result;

    if ( 1 == shift )
        setflag_o( highest_bit( result ) != highest_bit( original ) );
} //op_rol

template <typename T> void x64::op_ror( T * pval, uint8_t shift )
{
    assert( 0 != shift );
    T val = *pval;
    const size_t remaining = ( sizeof( T ) * 8 ) - shift;
    T result = ( val >> shift ) | ( val << remaining );
    setflag_c( ( val >> ( shift - 1 ) ) & 1 );
    *pval = result;

    if ( 1 == shift )
        setflag_o( highest_bit( result ) ^ second_highest_bit( result ) );
} //op_ror

template <typename T> void x64::op_rcl( T * pval, uint8_t shift )
{
    assert( 0 != shift );
    const uint32_t bit_width = sizeof( T ) * 8;
    T original = *pval;
    bool old_cf = flag_c();

    bool new_cf = ( original >> ( bit_width - shift ) ) & 1;
    T result = ( original << shift );
    result |= ( (T) old_cf << ( shift - 1 ) );
    if ( shift > 1 )
        result |= ( original >> ( bit_width + 1 - shift ) );

    if ( 1 == shift )
        setflag_o( new_cf ^ ( ( result >> ( bit_width - 1 ) ) & 1 ) );

    *pval = result;
    setflag_c( new_cf );
} //op_rcl

template <typename T> void x64::op_rcr( T * pval, uint8_t shift )
{
    assert( 0 != shift );
    const uint32_t bit_width = sizeof(T) * 8;
    T original = *pval;
    bool old_cf = flag_c();

    bool new_cf = ( original >> ( shift - 1 ) ) & 1;
    T result = ( original >> shift );
    result |= ( (T) old_cf << ( bit_width - shift ) );
    if ( shift > 1 )
        result |= ( original << ( bit_width + 1 - shift ) );

    if ( 1 == shift )
        setflag_o( ( ( original >> ( bit_width - 1 ) ) & 1 ) ^ old_cf );

    *pval = result;
    setflag_c( new_cf );
} //op_rcr

// For shl, shr, and sar O is only defined for shifts of 1 and A is never defined. Do what QEMU does: O is based on
// shifting just the last bit and A is cleared.

template <typename T> void x64::op_sal( T * pval, uint8_t shift ) // aka shl
{
    assert( 0 != shift );
    const size_t bitWidth = sizeof ( T ) * 8;
    T last = ( shift <= bitWidth ) ? (T) ( *pval << ( shift - 1 ) ) : 0; // the value prior to shifting the last bit
    T result = (T) ( last << 1 );
    if ( shift <= bitWidth )
        setflag_c( highest_bit( last ) );
    setflag_o( highest_bit( last ) != highest_bit( result ) );
    setflag_a( false );
    *pval = result;
    set_PSZ( result );
} //op_sal

template <typename T> void x64::op_shr( T * pval, uint8_t shift )
{
    assert( 0 != shift );
    const size_t bitWidth = sizeof ( T ) * 8;
    T last = ( shift <= bitWidth ) ? (T) ( *pval >> ( shift - 1 ) ) : 0;
    T result = last >> 1;
    if ( shift <= bitWidth )
        setflag_c( 0 != ( last & 1 ) );
    setflag_o( highest_bit( last ) );
    setflag_a( false );
    *pval = result;
    set_PSZ( result );
} //op_shr

template <typename T> void x64::op_sar( T * pval, uint8_t shift )
{
    assert( 0 != shift );
    using ST = std::make_signed_t<T>;
    ST original = *pval;
    const size_t bitWidth = sizeof ( T ) * 8;
    ST result;
    if ( shift <= bitWidth )
    {
        result = original >> ( shift - 1 );
        setflag_c( 0 != ( result & 1 ) );
        result >>= 1;
    }
    else
    {
        setflag_c( original < 0 );
        result = ( original < 0 ) ? (ST) -1 : 0;
    }
    setflag_o( false );
    setflag_a( false );
    *pval = result;
    set_PSZ( result );
} //op_sar

template <typename T> void x64::op_shift( T * pval, uint8_t operation, uint8_t shift )
{
    const uint8_t bitWidth = sizeof ( T ) * 8;
    if ( operation <= 1 )
        shift %= bitWidth;       // rol/ror counts are modulo the operand width
    else if ( operation <= 3 )
        shift %= bitWidth + 1;   // rcl/rcr rotate through CF as an extra bit

    if ( 0 == shift )
        return;

    assert( operation <= 7 );
    switch( operation )
    {
        case 0: op_rol( pval, shift ); break;
        case 1: op_ror( pval, shift ); break;
        case 2: op_rcl( pval, shift ); break;
        case 3: op_rcr( pval, shift ); break;
        case 4: op_sal( pval, shift ); break;   // aka shl
        case 5: op_shr( pval, shift ); break;
        case 6: unhandled(); break;
        case 7: op_sar( pval, shift ); break;
    }
} //op_shift

not_inlined void x64::unhandled()
{
    printf( "\n  instruction_start: %" PRIx64 ", rip %" PRIx64 ", op %x, base %" PRIx64 ", mem_size %" PRIx64 ", stack_top %" PRIx64 ", stack_size %" PRIx64 "\n", _instruction_start, rip, getui8( rip ), base, mem_size, stack_top, stack_size );
    printf( "_prefix.rex %#x, _prefix.size %#x, _prefix.sse2_repeat %#x, _prefix.segment %#x\n", _prefix.rex, _prefix.size, _prefix.sse2_repeat, _prefix.segment );
    printf( "_rex.W %#x, _rex.R %#x, _rex.X %#x, _rex.B %#x\n", _rex.W, _rex.R, _rex.X, _rex.B );
    printf( "_mod %#x, _reg %#x, _rm %#x\n", _mod, _reg, _rm );
    tracer.Trace( "\n  instruction_start %llx, rip %llx, op %x, base %llx, mem_size %llx, stack_top %llx, stack_size %llx\n", _instruction_start, rip, getui8( rip ), base, mem_size, stack_top, stack_size );
    tracer.Trace( "  _mod %u rexW %u, rexR %u, rexX %u, rexB %u, _reg %#x, _rm %#x\n", _mod, _rex.W, _rex.R, _rex.X, _rex.B, _reg, _rm );
    tracer.Trace( "  _displacement: %#llx, sibScale %u, sibIndex %u, sibBase %#x\n", _displacement, _sibScale, _sibIndex, _sibBase );
    force_trace_xregs();
    emulator_hard_termination( *this, "opcode not handled:", getui8( rip ) );
} //unhandled

/*
    https://wiki.osdev.org/X86-64_Instruction_Encoding#SIB

    Instructions that default to 64-bit operand size in long mode are: (all others default to 32-bit operand size)
        CALL (near)  ENTER      Jcc JrCXZ    JMP (near)  LEAVE       LGDT    LIDT    LLDT       LOOP        LOOPcc        LTR
        MOV CR(n)    MOV DR(n)  POP reg/mem  POP reg     POP FS      POP GS  POPFQ   PUSH imm8  PUSH imm32  PUSH reg/mem  PUSH reg
        PUSH FS      PUSH GS    PUSHFQ       RET (near)

    R/M addressing modes:

          +---------------------------------------------------------------------------------------------------------------------------------------------------------+
          | B.R/M                                                                                                                                                   |
          | 0.000 0.001 0.010 0.011 | 0.100          | 0.101              | 0.110 0.111 1.000 1.001 1.010 1.011 | 1.100          | 1.101              | 1.110 1.111 |
          | AX    CX    DX    BX    | SP             | BP                 | SI    DI    R8    R9    R10   R11   | R12            | R13                | R14   R15   |
      Mod +-------------------------+----------------+--------------------+-------------------------------------+----------------+--------------------+-------------+
      00  | [r/m]                   | [sib]          | [rip + disp32]     | [r/m]                               | [sib]          | [rip + disp32]     | [r/m]       |
          +-------------------------+----------------+--------------------+-------------------------------------+----------------+--------------------+-------------+
      01  | [r/m + disp8]           | [sib + disp8]  | [r/m + disp8]                                            | [sib + disp8]  | [r/m + disp8]                    |
          +-------------------------+----------------+----------------------------------------------------------+----------------+----------------------------------+
      10  | [r/m + disp32]          | [sib + disp32] | [r/m + disp32]                                           | [sib + disp32] | [r/m + disp32]                   |
          +-------------------------+----------------+----------------------------------------------------------+----------------+----------------------------------+
      11  | r/m                                                                                                                                                     |
          +---------------------------------------------------------------------------------------------------------------------------------------------------------+

    When R/M indicates that SIB should be used:

          +-----------+-------------------------------+------------------------+---------------------------------------------+------------------------+----------------------+
          |           | B.Base                                                                                                                                               |
      Mod |           | 0.000 0.001 0.010 0.011 0.100 | 0.101                  | 0.110 0.111 1.000 1.001 1.010 1.011 | 1.100 | 1.101                  | 1.110 1.111          |
      00  | X.Index   | AX    CX    DX    BX    SP    | BP                     | SI    DI    R8    R9    R10   R11   | R12   | R13                    | R14   R15            |
          +-----------+-------------------------------+------------------------+---------------------------------------------+------------------------+----------------------+
          | 0.000 AX  | [base + (index * s)]          | [(index * s) + disp32] | [base + (index * s)]                        | [(index * s) + disp32] | [base + (index * s)] |
          | 0.001 CX  |                               |                        |                                             |                        |                      |
          | 0.010 DX  |                               |                        |                                             |                        |                      |
          | 0.011 BX  |                               |                        |                                             |                        |                      |
          +-----------+-------------------------------+------------------------+---------------------------------------------+------------------------+----------------------+
          | 0.100 SP  | [base]                        | [disp32]               | [base]                                      | [disp32]               | [base]               |
          +-----------+-------------------------------+------------------------+---------------------------------------------+------------------------+----------------------+
          | 0.101 BP  | [base + (index * s)]          | [(index * s) + disp32] | [base + (index * s)]                        | [(index * s) + disp32] | [base + (index * s)] |
          | 0.110 SI  |                               |                        |                                             |                        |                      |
          | 0.111 DI  |                               |                        |                                             |                        |                      |
          | 1.000 R8  |                               |                        |                                             |                        |                      |
          | 1.001 R9  |                               |                        |                                             |                        |                      |
          | 1.010 R10 |                               |                        |                                             |                        |                      |
          | 1.000 R11 |                               |                        |                                             |                        |                      |
          | 1.011 R12 |                               |                        |                                             |                        |                      |
          | 1.101 R13 |                               |                        |                                             |                        |                      |
          | 1.110 R14 |                               |                        |                                             |                        |                      |
          | 1.111 R15 |                               |                        |                                             |                        |                      |
          +-----------+-------------------------------+------------------------+---------------------------------------------+------------------------+----------------------+

          +-----------+-------------------------------------------------------------------------------------------------+
          |           | B.Base                                                                                          |
      Mod |           | 0.000 0.001 0.010 0.011 0.100 0.101 0.110 0.111 1.000 1.001 1.010 1.011 1.100 1.101 1.110 1.111 |
      01  | X.Index   | AX    CX    DX    BX    SP    BP    SI    DI    R8    R9    R10   R11   R12   R13   R14   R15   |
          +-----------+-------------------------------------------------------------------------------------------------+
          | 0.000 AX  | [base + (index * s) + disp8]                                                                    |
          | 0.001 CX  |                                                                                                 |
          | 0.010 DX  |                                                                                                 |
          | 0.011 BX  |                                                                                                 |
          +-----------+-------------------------------------------------------------------------------------------------+
          | 0.100 SP  | [base + disp8]                                                                                  |
          +-----------+-------------------------------------------------------------------------------------------------+
          | 0.101 BP  | [base + (index * s) + disp8]                                                                    |
          | 0.110 SI  |                                                                                                 |
          | 0.111 DI  |                                                                                                 |
          | 1.000 R8  |                                                                                                 |
          | 1.001 R9  |                                                                                                 |
          | 1.010 R10 |                                                                                                 |
          | 1.000 R11 |                                                                                                 |
          | 1.011 R12 |                                                                                                 |
          | 1.101 R13 |                                                                                                 |
          | 1.110 R14 |                                                                                                 |
          | 1.111 R15 |                                                                                                 |
          +-----------+-------------------------------------------------------------------------------------------------+

          +-----------+-------------------------------------------------------------------------------------------------+
          |           | B.Base                                                                                          |
      Mod |           | 0.000 0.001 0.010 0.011 0.100 0.101 0.110 0.111 1.000 1.001 1.010 1.011 1.100 1.101 1.110 1.111 |
      10  | X.Index   | AX    CX    DX    BX    SP    BP    SI    DI    R8    R9    R10   R11   R12   R13   R14   R15   |
          +-----------+-------------------------------------------------------------------------------------------------+
          | 0.000 AX  | [base + (index * s) + disp32]                                                                   |
          | 0.001 CX  |                                                                                                 |
          | 0.010 DX  |                                                                                                 |
          | 0.011 BX  |                                                                                                 |
          +-----------+-------------------------------------------------------------------------------------------------+
          | 0.100 SP  | [base + disp32]                                                                                 |
          +-----------+-------------------------------------------------------------------------------------------------+
          | 0.101 BP  | [base + (index * s) + disp32]                                                                   |
          | 0.110 SI  |                                                                                                 |
          | 0.111 DI  |                                                                                                 |
          | 1.000 R8  |                                                                                                 |
          | 1.001 R9  |                                                                                                 |
          | 1.010 R10 |                                                                                                 |
          | 1.000 R11 |                                                                                                 |
          | 1.011 R12 |                                                                                                 |
          | 1.101 R13 |                                                                                                 |
          | 1.110 R14 |                                                                                                 |
          | 1.111 R15 |                                                                                                 |
          +-----------+-------------------------------------------------------------------------------------------------+

    REX byte structure
      Bit(s)  Value   Description
      ------  -----   -----------
      [7:4]   0100    Fixed bit pattern to identify a REX prefix.
      [3]     W       Width: 1 for 64-bit operand size. 0 for default (usually 32-bit).
      [2]     R       Reg field extension: Extension bit for the reg field in ModR/M.
      [1]     X       Index field extension: Extension bit for the index field in SIB.
      [0]     B       Base/r/m field extension: Extension bit for the r/m or base field.

    SIB byte structure
      Bit(s)  Value   Description
      ------  -----   -----------
      [7:6]   scale   Scale: Determines the scaling factor (1, 2, 4, or 8) to be applied to the index register.
      [5:3]   index   Index: Specifies a register to be used as an index into memory. The REX.X bit can extend this field.
                      5 in extended index indicates no index register is used. if the base register is rip, it's rip-relative addressing
      [2:0]   base    Base: Specifies a register to be used as the base for the address calculation. The REX.B bit can extend this field.

    R/M byte:
      mod      r/m     Interpretation
      ---      ---     --------------
      11       000-111 Register-direct addressing: The operand is a register. The r/m field, along with REX.B, selects one of the 16 general-purpose registers (RAX-R15).
      00       100     SIB byte required: The ModR/M byte is followed by a SIB byte to specify a complex memory address.
      00       101     RIP-relative addressing: This is a special case in 64-bit mode where the memory address is calculated relative to the instruction pointer (RIP).
                       The r/m=101 and mod=00 combination, which typically specifies a base register in other modes, is repurposed for this.
                       For 32-bit compatibility mode, rip is ignored and just the displacement is used.
      01/10    100     SIB byte required, with 8-bit (mod=01) or 32-bit (mod=10) displacement.

*/

always_inlined void x64::decode_sib()
{
    assert( ( _mod < 3 ) && ( 4 == ( _rm & 7 ) ) ); // SIB byte required
    uint8_t sib = get_rip8();
    _sibScale = sib >> 6;
    _sibIndex = ( ( sib >> 3 ) & 7 );
    if ( _rex.X )
        _sibIndex |= 8;
    _sibBase = ( sib & 7 );

    if ( ( 2 == _mod ) || ( ( 0 == _mod ) && ( 5 == _sibBase ) ) ) // 32-bit displacement
        _displacement = (int32_t) get_rip32();
    else if ( 1 == _mod ) // 8-bit displacement
        _displacement = (int8_t) get_rip8();

    if ( _rex.B )
    {
        _sibBase |= 8;
        _rm &= 7;        // clear bit 3 set in decode_rex since there is an SIB
    }
} //decode_sib

always_inlined void x64::decode_rex()
{
    if ( 0 == _prefix.rex )
        _rex.All = 0; // always happens in mode32
    else
    {
        assert( 0x40 == ( 0xf0 & _prefix.rex ) );
        _rex.W = ( 0 != ( _prefix.rex & 8 ) );      // W = wide (64-bit), not 32-bit
        _rex.R = ( 0 != ( _prefix.rex & 4 ) );      // high bit for _reg
        _rex.X = ( 0 != ( _prefix.rex & 2 ) );      // high bit for _sibIndex
        _rex.B = ( _prefix.rex & 1 );               // high bit for _rm or _sibBase

        if ( _rex.R )
            _reg |= 8;
        if ( _rex.B )
            _rm |= 8;
    }
} //decode_rex

X64_DISPATCH_HELPER void x64::decode_rm()
{
    uint8_t modRM = get_rip8();
    _rm = ( modRM & 7 );             // register or memory operand
    uint8_t saved_rm = _rm;
    _reg = ( ( modRM >> 3 ) & 7 );   // register operand
    _mod = ( modRM >> 6 );           // this indicates whether the _rm operand is a register or memory location

    decode_rex();                    // checking for mode32 here makes x32 a bit faster and x64 a bit more slower, so don't do it

    if ( _mod < 3 ) // if r/m refers to memory
    {
        if ( 4 == saved_rm )
            decode_sib();
        else if ( ( 2 == _mod ) || ( ( 0 == _mod ) && ( 5 == saved_rm ) ) ) // 32-bit displacement
            _displacement = (int32_t) get_rip32();
        else if ( 1 == _mod ) // 8-bit displacement
            _displacement = (int8_t) get_rip8();
    }
} //decode_rm

const char * x64::register_name( uint8_t reg, uint8_t byte_width, bool is_xmm )
{
    if ( is_xmm )
        return xmm_names[ reg ];
    if ( 1 == byte_width )
    {
        if ( 0 == _prefix.rex ) // both _rm and _reg change behavior if a REX prefix is specified and old h registers can't be expressed
            return register_names8_old[ reg ];
        return register_names8[ reg ];
    }
    if ( 2 == byte_width )
        return register_names16[ reg ];
    if ( 4 == byte_width || mode32 )
        return register_names32[ reg ];
    if ( 8 != byte_width )
        unhandled();

    return register_names[ reg ];
} //register_name

const char * x64::rm_displacement_string()
{
    // A 64-bit hex displacement needs at most 0x plus 16 digits and a terminator.
    static char disp[ sizeof( "0xffffffffffffffff" ) ] = {0};
    if ( mode32 )
        snprintf( disp, _countof( disp ), "%#x", (unsigned int) _displacement );
    else
        snprintf( disp, _countof( disp ), "%#llx", (unsigned long long) _displacement );
    return disp;
} //rm_displacement_string

const char * x64::rm_string( uint8_t byte_width, bool is_xmm )
{
    static char rmstr[ 80 ] = {0};

    if ( _mod < 3 )
    {
        if ( 4 == ( _rm & 7 ) ) // SIB byte is used
        {
            if ( 0 == _mod )
            {
                if ( 4 == _sibIndex )
                {
                    if ( 5 == ( _sibBase & 7 ) ) // [disp32]
                        snprintf( rmstr, _countof( rmstr ), "[ %s ]", rm_displacement_string() );
                    else // [base]
                        snprintf( rmstr, _countof( rmstr ), "[ %s ]", register_name( _sibBase ) );
                }
                else if ( 5 == ( _sibBase & 7 ) ) // [(index * s) + disp32]
                {
                    if ( 0 == _sibScale )
                        snprintf( rmstr, _countof( rmstr ), "[ %s + %s ]", register_name( _sibIndex ), rm_displacement_string() );
                    else
                        snprintf( rmstr, _countof( rmstr ), "[ ( %s << %u ) + %s ]", register_name( _sibIndex ), _sibScale, rm_displacement_string() );
                }
                else // [base + (index * s)]
                {
                    if ( 0 == _sibScale )
                        snprintf( rmstr, _countof( rmstr ), "[ %s + %s ]", register_name( _sibBase ), register_name( _sibIndex ) );
                    else
                        snprintf( rmstr, _countof( rmstr ), "[ %s + ( %s << %u ) ]", register_name( _sibBase ), register_name( _sibIndex ), _sibScale );
                }
            }
            else // ( 1 == _mod || 2 == _mod )
            {
                if ( 4 == _sibIndex )
                    snprintf( rmstr, _countof( rmstr ), "[ %s + %s ]", register_name( _sibBase ), rm_displacement_string() );
                else if ( 0 == _sibScale )
                    snprintf( rmstr, _countof( rmstr ), "[ %s + %s + %s ]", register_name( _sibBase ), register_name( _sibIndex ), rm_displacement_string() );
                else
                    snprintf( rmstr, _countof( rmstr ), "[ %s + ( %s << %u ) + %s ]", register_name( _sibBase ), register_name( _sibIndex ), _sibScale, rm_displacement_string() );
            }
        }
        else if ( 0 == _mod )
        {
            if ( 5 == ( _rm & 7 ) ) // [rip + disp32] RIP-relative addressing (64-bit) OR [disp32] addressing (32-bit)
            {
                if ( mode32 ) // no rip-relative addressing in 32-bit mode
                    snprintf( rmstr, _countof( rmstr ), "[ %s ]", rm_displacement_string() );
                else
                    snprintf( rmstr, _countof( rmstr ), "[ rip + %s ]", rm_displacement_string() );
            }
            else
            {
                assert( ( _rm <= 3 ) || ( _rm >= 6 && _rm <= 11 ) || ( _rm >= 14 && _rm <= 15 ) );
                snprintf( rmstr, _countof( rmstr ), "[ %s ]", register_name( _rm ) );
            }
        }
        else if ( 1 == _mod || 2 == _mod ) // [r/m + disp8]
            snprintf( rmstr, _countof( rmstr ), "[ %s + %s ]", register_name( _rm ), rm_displacement_string() );
        else
            unhandled();

        return rmstr;
    }

    return register_name( _rm, byte_width, is_xmm );
} //rm_string

uint32_t bitscan( uint64_t x )
{
    uint32_t bit = 0;
    while ( 0 != x )
    {
        if ( x & 1 )
            return bit;
        bit++;
        x >>= 1;
    }
    return 0; // undefined
} //bitscan

uint32_t bitscan_reverse( uint64_t x )
{
    uint32_t bit = 63;
    while ( 0 != x )
    {
        if ( x & 0x8000000000000000 )
            return bit;
        bit--;
        x <<= 1;
    }
    return 0; // undefined
} //bitscan_reverse

uint8_t saturate_i16_to_ui8( int16_t x )
{
    if ( x > UINT8_MAX )
        return UINT8_MAX;
    if ( x < 0 )
        return 0;
    return (uint8_t) x;
} //saturate_i16_to_ui8

int8_t saturate_i16_to_i8( int16_t x )
{
    if ( x > INT8_MAX )
        return INT8_MAX;
    if ( x < INT8_MIN )
        return INT8_MIN;
    return (int8_t) x;
} //saturate_i16_to_i8

int16_t saturate_ui32_to_i16( uint32_t x )
{
    if ( x > INT16_MAX )
        return INT16_MAX;
    return (uint16_t) x;
} //saturate_ui32_to_i16

int16_t saturate_i32_to_i16( int32_t x )
{
    if ( x > INT16_MAX )
        return INT16_MAX;
    if ( x < INT16_MIN )
        return INT16_MIN;
    return (int16_t) x;
} //saturate_i32_to_i16

template <typename T> T do_fmin( T a, T b )
{
    if ( ( 0.0 == a ) && ( 0.0 == b ) )
        return b;

    if ( my_isnan( a ) || my_isnan( b ) )
        return b;

    return get_min( a, b );
} //do_fmin

template <typename T> T do_fmax( T a, T b )
{
    if ( ( 0.0 == a ) && ( 0.0 == b ) )
        return b;

    if ( my_isnan( a ) || my_isnan( b ) )
        return b;

    return get_max( a, b );
} //do_fmax

float set_float_sign( float f, bool sign )
{
    uint32_t val = sign ? ( ( * (uint32_t *) &f ) | 0x80000000 ) : ( ( * (uint32_t *) &f ) & 0x7fffffff );
    return * (float *) &val;
} //set_float_sign

double set_double_sign( double d, bool sign )
{
    uint64_t val = sign ? ( ( * (uint64_t *) &d ) | 0x8000000000000000 ) : ( ( * (uint64_t *) &d ) & 0x7fffffffffffffff );
    return * (double *) &val;
} //set_double_sign

#if NATIVE_X87_LONG_DOUBLE

    void set_x87_control_word( uint16_t cw )
    {
        if ( ( g_State & stateTraceInstructions ) && tracer.IsEnabled() )
            tracer.Trace( "setting hardware x87 precision to %u\n", ( cw >> 8 ) & 3 );
        cw |= 0x7f; // never enable fp exceptions. glibc will try to set flags to 0x2400 when rounding long doubles on occasion
        __asm__ __volatile__("fldcw %0" : /* No outputs */ : "m"(cw) /* Input */);
    } //set_x87_control_word

    #if 0 // unused for now
    uint16_t get_x87_control_word()
    {
        uint16_t cw;
        __asm__ __volatile__("fnstcw %0" : "=m"(cw));
        return cw;
    } //get_x87_control_word
    #endif

#else // NATIVE_X87_LONG_DOUBLE x87 support

    void set_x87_control_word( uint16_t cw )
    {
        if ( ( g_State & stateTraceInstructions ) && tracer.IsEnabled() )
            tracer.Trace( "setting software x87 precision to %u\n", ( cw >> 8 ) & 3 );
        cw |= 0x7f; // never enable fp exceptions. glibc will try to set flags to 0x2400 when rounding long doubles on occasion
        ext80::control_word_ref() = cw;
    } //set_x87_control_word

    inline float80_t ext80_to_float80_t( ext80 er )
    {
        float80_t r;
        er.to_bytes_le( r.get_bytes() );
        return r;
    } //ext80_to_float80_t

#endif //NATIVE_X87_LONG_DOUBLE

// These work on the bytes of x87 values because hosts differ in what they do to NaNs in floating point registers

static float80_t f80_from_parts( bool sign, uint64_t significand )
{
    float80_t r = f80_from_d( 0.0 );
    uint8_t * p = r.get_bytes();
    for ( int i = 0; i < 8; i++ )
        p[ i ] = (uint8_t) ( significand >> ( 8 * i ) );
    p[ 8 ] = 0xff;
    p[ 9 ] = sign ? 0xff : 0x7f;
    return r;
} //f80_from_parts

static uint64_t f80_significand( float80_t & x )
{
    uint64_t significand = 0;
    for ( int i = 0; i < 8; i++ )
        significand |= ( (uint64_t) x.get_bytes()[ i ] ) << ( 8 * i );
    return significand;
} //f80_significand

static float80_t handle_f80_math_nan( float80_t a, float80_t b ) // at least one is a NaN
{
    // x87 rules, from table 4-7 in volume 1 of the Intel SDM. sse is different; see handle_math_nan.
    // With two NaNs, a quiet one is chosen over a signaling one, then the larger significand, then the positive one.

    const uint64_t quiet_bit = 0x4000000000000000;
    uint64_t siga = f80_significand( a );
    uint64_t sigb = f80_significand( b );
    bool signa = ( 0 != ( a.get_bytes()[ 9 ] & 0x80 ) );
    bool signb = ( 0 != ( b.get_bytes()[ 9 ] & 0x80 ) );
    bool nana = ( 0xff == a.get_bytes()[ 8 ] && 0x7f == ( a.get_bytes()[ 9 ] & 0x7f ) && 0 != ( siga << 1 ) );
    bool nanb = ( 0xff == b.get_bytes()[ 8 ] && 0x7f == ( b.get_bytes()[ 9 ] & 0x7f ) && 0 != ( sigb << 1 ) );
    bool use_a = nana;

    if ( nana && nanb )
    {
        if ( siga != sigb )
            use_a = ( siga > sigb ); // the quiet bit is the highest one that can differ, so this covers the first two rules
        else
            use_a = !signa;
    }

    return use_a ? f80_from_parts( signa, siga | quiet_bit ) : f80_from_parts( signb, sigb | quiet_bit );
} //handle_f80_math_nan

// Memory operands of x87 math. Unlike fld, a signaling NaN isn't made quiet before the operation chooses between two NaNs.

static float80_t f80_from_m32( uint32_t x )
{
    if ( 0x7f800000 == ( x & 0x7f800000 ) && 0 != ( x & 0x007fffff ) )
        return f80_from_parts( 0 != ( x >> 31 ), 0x8000000000000000 | ( ( (uint64_t) ( x & 0x007fffff ) ) << 40 ) );

    float f;
    memcpy( &f, &x, sizeof( f ) );
    return f80_from_f( f );
} //f80_from_m32

static float80_t f80_from_m64( uint64_t x )
{
    if ( 0x7ff0000000000000 == ( x & 0x7ff0000000000000 ) && 0 != ( x & 0x000fffffffffffff ) )
        return f80_from_parts( 0 != ( x >> 63 ), 0x8000000000000000 | ( ( x & 0x000fffffffffffff ) << 11 ) );

    double d;
    memcpy( &d, &x, sizeof( d ) );
    return f80_from_d( d );
} //f80_from_m64

double float_to_double( float f ) // platforms including RISC-V 64 don't have the notion of -nan. They convert a float 0xffc00000 (-nan) to 0x7ff8000000000000 (nan).
{
    const uint64_t neg_nan = 0xfff8000000000000;

    if ( 0xffc00000 == * (uint32_t *) &f ) // -nan
        return * (double *) &neg_nan;

    return (double) f; // casting works for other cases
} //float_to_double

float double_to_float( double d ) // platforms including RISC-V 64 don't have the notion of -nan.
{
    const uint32_t neg_nan = 0xffc00000;

    if ( 0xfff8000000000000 == * (uint64_t *) &d ) // -nan
        return * (float *) &neg_nan;

    return (float) d; // casting works for other cases
} //double_to_float

// x86 math never returns a signaling NaN. It sets the top fraction bit, which makes the NaN quiet, and keeps the rest of the value.

static float quiet_nan( float f )
{
    uint32_t x;
    memcpy( &x, &f, sizeof( x ) );
    x |= 0x00400000;
    memcpy( &f, &x, sizeof( f ) );
    return f;
} //quiet_nan

static double quiet_nan( double d )
{
    uint64_t x;
    memcpy( &x, &d, sizeof( x ) );
    x |= 0x0008000000000000;
    memcpy( &d, &x, sizeof( d ) );
    return d;
} //quiet_nan

template <typename T> T x64::handle_math_nan( T a, T b ) // sse returns the first operand if it's a NaN
{
    if ( my_isnan( a ) )
        return quiet_nan( a );

    assert( my_isnan( b ) );
    return quiet_nan( b );
} //handle_math_nan

#if NATIVE_X87_LONG_DOUBLE
long double x64::handle_math_nan( long double a, long double b )
{
    return handle_f80_math_nan( f80_from_ld( a ), f80_from_ld( b ) ).getld();
} //handle_math_nan
#endif

float80_t do_f80_chs( float80_t x ) // change the sign of the number
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( - x.getld() );
    #else
        return ext80_to_float80_t( ext80::from_bytes_le( x.get_bytes() ).negated() );
    #endif
} //do_f80_chs

float80_t do_f80_fabs( float80_t x ) // get the absolute value
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( fabsl( x.getld() ) );
    #else
        return ext80_to_float80_t( ext80::from_bytes_le( x.get_bytes() ).abs_self() );
    #endif
} //do_f80_fabs

float80_t do_f80_ldexp( float80_t x, int n )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( ldexpl( x.getld(), n ) );
    #else
        return ext80_to_float80_t( ext80::from_bytes_le( x.get_bytes() ).ldexp( n ) );
    #endif
} //do_f80_ldexp

float80_t do_f80_frexp( float80_t x, int * exponent )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( frexpl( x.getld(), exponent ) );
    #else
        return ext80_to_float80_t( ext80::from_bytes_le( x.get_bytes() ).frexp( exponent ) );
    #endif
} //do_f80_ldexp

float80_t do_f80_log2( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( log2l( x.getld() ) );
    #else
        return ext80_to_float80_t( ext80::from_bytes_le( x.get_bytes() ).log2() );
    #endif
} //do_f80_log2

float80_t do_f80_sin( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        // the host's x87 instruction, so the argument reduction is the hardware's (see ext80::sin)
        long double a = x.getld(), r;
        __asm__ __volatile__( "fldt %1; fsin; fstpt %0" : "=m"( r ) : "m"( a ) : "st", "memory" );
        return f80_from_ld( r );
    #else
        return ext80_to_float80_t( ext80::sin( ext80::from_bytes_le( x.get_bytes() ) ) );
    #endif
} //do_f80_sin

float80_t do_f80_cos( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        // the host's x87 instruction, so the argument reduction is the hardware's (see ext80::cos)
        long double a = x.getld(), r;
        __asm__ __volatile__( "fldt %1; fcos; fstpt %0" : "=m"( r ) : "m"( a ) : "st", "memory" );
        return f80_from_ld( r );
    #else
        return ext80_to_float80_t( ext80::cos( ext80::from_bytes_le( x.get_bytes() ) ) );
    #endif
} //do_f80_cos

float80_t do_f80_tan( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        // the host's x87 instruction, so the argument reduction is the hardware's (see ext80::tan)
        long double a = x.getld(), r;
        __asm__ __volatile__( "fldt %1; fptan; fstp %%st(0); fstpt %0" : "=m"( r ) : "m"( a ) : "st", "st(1)", "memory" );
        return f80_from_ld( r );
    #else
        return ext80_to_float80_t( ext80::tan( ext80::from_bytes_le( x.get_bytes() ) ) );
    #endif
} //do_f80_tan

bool do_f80_isnan( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        return my_isnan( x.getld() );
    #else
        return ext80::from_bytes_le( x.get_bytes() ).is_nan();
    #endif
} //do_f80_isnan

bool do_f80_isinf( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        return my_isinf( x.getld() );
    #else
        return ext80::from_bytes_le( x.get_bytes() ).is_inf();
    #endif
} //do_f80_isinf

bool do_f80_iszero( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        return ( 0.0 == x.getld() ); // should work for both 0.0 and -0.0
    #else
        return ext80::from_bytes_le( x.get_bytes() ).is_zero();
    #endif
} //do_f80_iszero

bool do_f80_signbit( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        return signbit( x.getld() );
    #else
        return ext80::from_bytes_le( x.get_bytes() ).signbit();
    #endif
} //do_f80_signbit

float80_t do_f80_atan2( float80_t y, float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( atan2l( y.getld(), x.getld() ) );
    #else
        return ext80_to_float80_t( ext80::atan2( ext80::from_bytes_le( y.get_bytes() ), ext80::from_bytes_le( x.get_bytes() ) ) );
    #endif
} //do_f80_atan2

float80_t do_f80_sqrt( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( sqrtl( x.getld() ) );
    #else
        return ext80_to_float80_t( ext80::sqrt( ext80::from_bytes_le( x.get_bytes() ) ) );
    #endif
} //do_f80_sqrt

float80_t do_f80_pow( float80_t a, float80_t b )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( powl( a.getld(), b.getld() ) );
    #else
        return ext80_to_float80_t( ext80::from_bytes_le( a.get_bytes() ).pow( ext80::from_bytes_le( b.get_bytes() ) ) );
    #endif
} //do_f80_pow

float80_t do_f80_trunc( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( truncl( x.getld() ) );
    #else
        return ext80_to_float80_t( ext80::from_bytes_le( x.get_bytes() ).trunc() );
    #endif
} //do_f80_trunc

float80_t do_f80_round( float80_t x, uint16_t rmode )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( round_ldouble_from_ldouble( x.getld(), (uint8_t) ( rmode >> 10 ) ) );
    #else
        return ext80_to_float80_t( ext80::from_bytes_le( x.get_bytes() ).round_mode( rmode ) );
    #endif
} //do_f80_round

// x87 exceptions are emulated as masked responses: an operation sets the exception flags in the status word, and
// unmasking an exception doesn't fault. An operation that rounds also sets C1 when it rounded the magnitude up, and
// clears it otherwise.

void x64::x87_set_flags( uint16_t sw )
{
    x87_fpu_status_word = (uint16_t) ( ( x87_fpu_status_word & ~0x200 ) | ( sw & 0x23f ) );
} //x87_set_flags

static inline uint16_t f80_sign_exponent( float80_t x ) // the bytes are little-endian on every host
{
    return (uint16_t) ( x.get_bytes()[ 8 ] | ( x.get_bytes()[ 9 ] << 8 ) );
} //f80_sign_exponent

static inline bool f80_is_nan_bits( float80_t x )
{
    return ( 0x7fff == ( f80_sign_exponent( x ) & 0x7fff ) ) && ( 0 != ( f80_significand( x ) & 0x7fffffffffffffff ) );
} //f80_is_nan_bits

static inline bool f80_is_snan_bits( float80_t x )
{
    return f80_is_nan_bits( x ) && ( 0 == ( f80_significand( x ) & 0x4000000000000000 ) );
} //f80_is_snan_bits

static inline bool f80_is_denormal_bits( float80_t x )
{
    return ( 0 == ( f80_sign_exponent( x ) & 0x7fff ) ) && ( 0 != f80_significand( x ) );
} //f80_is_denormal_bits

#if NATIVE_X87_LONG_DOUBLE

    // The host's x87 has the guest's control word, with exceptions masked (see set_x87_control_word), so running
    // the guest's instruction on it gives the result, the exception flags and C1 that the guest's x87 would.

    #define NATIVE_X87_BINOP( insn ) \
        __asm__ __volatile__( "fnclex; fldt %3; fldt %2; " insn " %%st(1), %%st; fnstsw %1; fstpt %0; fstp %%st(0)" \
                              : "=m"( r ), "=m"( sw ) : "m"( a ), "m"( b ) : "st", "st(1)", "memory" )

    static long double native_x87_binop( int op, long double a, long double b, uint16_t & sw )
    {
        long double r;
        switch ( op )
        {
            case 0: NATIVE_X87_BINOP( "fadd" ); break;
            case 1: NATIVE_X87_BINOP( "fsub" ); break;
            case 2: NATIVE_X87_BINOP( "fmul" ); break;
            default: NATIVE_X87_BINOP( "fdiv" ); break;
        }
        return r;
    } //native_x87_binop

    #define NATIVE_X87_UNARY( insn ) \
        __asm__ __volatile__( "fnclex; fldt %2; " insn "; fnstsw %1; fstpt %0" : "=m"( r ), "=m"( sw ) : "m"( a ) : "st", "memory" )

    #define NATIVE_X87_STORE( insn ) \
        __asm__ __volatile__( "fnclex; fldt %2; " insn " %0; fnstsw %1" : "=m"( r ), "=m"( sw ) : "m"( a ) : "st", "memory" )

    static void native_x87_store( long double a, double & r, uint16_t & sw ) { NATIVE_X87_STORE( "fstpl" ); }
    static void native_x87_store( long double a, float & r, uint16_t & sw ) { NATIVE_X87_STORE( "fstps" ); }

    static void native_x87_store_int( long double a, int16_t & r, uint16_t & sw, bool truncate )
    {
        if ( truncate ) NATIVE_X87_STORE( "fisttps" ); else NATIVE_X87_STORE( "fistps" );
    }
    static void native_x87_store_int( long double a, int32_t & r, uint16_t & sw, bool truncate )
    {
        if ( truncate ) NATIVE_X87_STORE( "fisttpl" ); else NATIVE_X87_STORE( "fistpl" );
    }
    static void native_x87_store_int( long double a, int64_t & r, uint16_t & sw, bool truncate )
    {
        if ( truncate ) NATIVE_X87_STORE( "fisttpll" ); else NATIVE_X87_STORE( "fistpll" );
    }

    float80_t x64::x87_binop( int op, float80_t a, float80_t b )
    {
        uint16_t sw;
        long double r = native_x87_binop( op, a.getld(), b.getld(), sw );
        x87_set_flags( sw );
        return f80_from_ld( r );
    } //x87_binop

#else

    float80_t x64::x87_binop( int op, float80_t a, float80_t b )
    {
        ext80 ea = ext80::from_bytes_le( a.get_bytes() );
        ext80 eb = ext80::from_bytes_le( b.get_bytes() );

        if ( ea.is_nan() || eb.is_nan() ) // only a signaling NaN raises a flag: invalid
        {
            x87_set_flags( ( ea.is_snan() || eb.is_snan() ) ? ext80::SW_IE : 0 );
            return handle_f80_math_nan( a, b );
        }

        ext80::clear_status();
        ext80 r;
        switch ( op )
        {
            case 0: r = ea + eb; break;
            case 1: r = ea - eb; break;
            case 2: r = ea * eb; break;
            default: r = ea / eb; break;
        }
        x87_set_flags( ext80::get_status() );
        return ext80_to_float80_t( r );
    } //x87_binop

#endif

// x87 state and the instructions that work on the bits of registers. Working on bits keeps results exact and the
// same on every host, whether or not it has an x87.

static float80_t f80_pack( bool sign, uint16_t biased_exponent, uint64_t significand )
{
    float80_t r = f80_from_d( 0.0 );
    uint8_t * p = r.get_bytes();
    for ( int i = 0; i < 8; i++ )
        p[ i ] = (uint8_t) ( significand >> ( 8 * i ) );
    uint16_t se = (uint16_t) ( ( biased_exponent & 0x7fff ) | ( sign ? 0x8000 : 0 ) );
    p[ 8 ] = (uint8_t) se;
    p[ 9 ] = (uint8_t) ( se >> 8 );
    return r;
} //f80_pack

static inline float80_t f80_indefinite() { return f80_pack( true, 0x7fff, 0xc000000000000000 ); }

// fld1, fldl2t, fldl2e, fldpi, fldlg2, fldln2, and fldz. Rounding the infinitely precise constants to 64 bits gives
// these significands for round to nearest. The rounding control picks the one below or above where they differ.

float80_t x64::x87_constant( uint8_t which )
{
    static const uint16_t exponents[ 7 ] = { 0x3fff, 0x4000, 0x3fff, 0x4000, 0x3ffd, 0x3ffe, 0 };
    static const uint64_t significands[ 7 ] = { 0x8000000000000000, 0xd49a784bcd1b8afe, 0xb8aa3b295c17f0bc, 0xc90fdaa22168c235,
                                                0x9a209a84fbcff799, 0xb17217f7d1cf79ac, 0 };
    uint64_t sig = significands[ which ];
    uint8_t rc = get_x87_rounding_mode();
    if ( 1 == which && ROUNDING_MODE_CEILING == rc ) // log2(10) rounds down to nearest
        sig++;
    else if ( which >= 2 && which <= 5 && ( ROUNDING_MODE_FLOOR == rc || ROUNDING_MODE_TRUNCATE == rc ) ) // these round up to nearest
        sig--;
    return f80_pack( false, exponents[ which ], sig );
} //x87_constant

static uint16_t f80_tag( float80_t x ) // 0 valid, 1 zero, 2 special. 3 (empty) comes from fp_tag_empty
{
    uint16_t e = f80_sign_exponent( x ) & 0x7fff;
    uint64_t s = f80_significand( x );
    if ( 0 == e )
        return ( 0 == s ) ? 1 : 2; // zero, or a denormal
    if ( 0x7fff == e || 0 == ( s >> 63 ) )
        return 2; // infinity, NaN, or an unsupported encoding
    return 0;
} //f80_tag

uint16_t x64::x87_tag_word() // indexed by physical register, not by stack position
{
    uint16_t tw = 0;
    for ( uint32_t i = 0; i < _countof( fregs ); i++ )
    {
        uint16_t tag = ( fp_tag_empty & ( 1 << i ) ) ? 3 : f80_tag( fregs[ i ] );
        tw |= (uint16_t) ( tag << ( 2 * i ) );
    }
    return tw;
} //x87_tag_word

void x64::x87_set_tag_word( uint16_t tw ) // only empty matters. the other tags follow from the values
{
    fp_tag_empty = 0;
    for ( uint32_t i = 0; i < _countof( fregs ); i++ )
        if ( 3 == ( ( tw >> ( 2 * i ) ) & 3 ) )
            fp_tag_empty |= (uint8_t) ( 1 << i );
} //x87_set_tag_word

void x64::x87_init() // fninit
{
    x87_fpu_control_word = 0x37f;
    set_x87_control_word( x87_fpu_control_word );
    x87_fpu_status_word = 0;
    fp_sp = 0;
    fp_tag_empty = 0xff;
} //x87_init

// fnstenv, fldenv, fnsave and frstor. With a 66 prefix the environment is 14 bytes of 16-bit fields. Otherwise it's
// 28 bytes, with each field in a 4-byte slot. The instruction and data pointers and the last opcode aren't tracked,
// so they're stored as 0. Returns the size of the environment, which is where fnsave puts st(0) through st(7).

uint32_t x64::x87_store_env( uint64_t ea )
{
    update_x87_status_top();
    if ( 0x66 == _prefix.size )
    {
        setui16( ea + 0, x87_fpu_control_word );
        setui16( ea + 2, x87_fpu_status_word );
        setui16( ea + 4, x87_tag_word() );
        for ( uint32_t o = 6; o < 14; o += 2 )
            setui16( ea + o, 0 );
        return 14;
    }

    // the upper halves of the first three slots are reserved. Intel CPUs store them as 1s
    setui32( ea + 0, 0xffff0000 | x87_fpu_control_word );
    setui32( ea + 4, 0xffff0000 | x87_fpu_status_word );
    setui32( ea + 8, 0xffff0000 | x87_tag_word() );
    for ( uint32_t o = 12; o < 28; o += 4 )
        setui32( ea + o, 0 );
    return 28;
} //x87_store_env

uint32_t x64::x87_load_env( uint64_t ea )
{
    uint16_t cw, sw, tw;
    uint32_t len;
    if ( 0x66 == _prefix.size )
    {
        cw = getui16( ea + 0 );
        sw = getui16( ea + 2 );
        tw = getui16( ea + 4 );
        len = 14;
    }
    else
    {
        cw = (uint16_t) getui32( ea + 0 );
        sw = (uint16_t) getui32( ea + 4 );
        tw = (uint16_t) getui32( ea + 8 );
        len = 28;
    }

    x87_fpu_control_word = cw;
    set_x87_control_word( cw );
    x87_fpu_status_word = sw;
    fp_sp = ( sw >> 11 ) & 7;
    x87_set_tag_word( tw );
    return len;
} //x87_load_env

void x64::x87_fsave( uint64_t ea ) // registers are stored in stack order: st(0) first
{
    uint32_t len = x87_store_env( ea );
    for ( uint8_t i = 0; i < _countof( fregs ); i++ )
        memcpy( getmem( ea + len + i * 10 ), peek_fp( i ).get_bytes(), 10 );
    x87_init();
} //x87_fsave

void x64::x87_frstor( uint64_t ea )
{
    uint32_t len = x87_load_env( ea );
    for ( uint8_t i = 0; i < _countof( fregs ); i++ )
        memcpy( fregs[ ( i + fp_sp ) % _countof( fregs ) ].get_bytes(), getmem( ea + len + i * 10 ), 10 );
    trace_fregs();
} //x87_frstor

// fxsave and fxrstor: 512 bytes. The tag byte has a bit set for each physical register that isn't empty. st(0)
// through st(7) are 16 bytes apart in stack order, then the xmm registers: 8 in 32-bit mode, 16 in 64-bit mode.

void x64::x87_fxsave( uint64_t ea )
{
    update_x87_status_top();
    setui16( ea + 0, x87_fpu_control_word );
    setui16( ea + 2, x87_fpu_status_word );
    setui8( ea + 4, (uint8_t) ~fp_tag_empty );
    setui8( ea + 5, 0 );
    setui16( ea + 6, 0 );  // last opcode
    setui64( ea + 8, 0 );  // instruction pointer
    setui64( ea + 16, 0 ); // data pointer
    setui32( ea + 24, mxcsr );
    setui32( ea + 28, 0xffff ); // mxcsr_mask: the bits ldmxcsr can set, including DAZ

    for ( uint8_t i = 0; i < _countof( fregs ); i++ )
    {
        uint8_t * p = getmem( ea + 32 + i * 16 );
        memcpy( p, peek_fp( i ).get_bytes(), 10 );
        memset( p + 10, 0, 6 );
    }

    uint32_t count = mode32 ? 8 : 16;
    for ( uint32_t i = 0; i < count; i++ )
        memcpy( getmem( ea + 160 + i * 16 ), &xregs[ i ], 16 );
} //x87_fxsave

void x64::x87_fxrstor( uint64_t ea )
{
    x87_fpu_control_word = getui16( ea + 0 );
    set_x87_control_word( x87_fpu_control_word );
    x87_fpu_status_word = getui16( ea + 2 );
    fp_sp = ( x87_fpu_status_word >> 11 ) & 7;
    fp_tag_empty = (uint8_t) ~getui8( ea + 4 );
    mxcsr = getui32( ea + 24 );

    for ( uint8_t i = 0; i < _countof( fregs ); i++ )
        memcpy( fregs[ ( i + fp_sp ) % _countof( fregs ) ].get_bytes(), getmem( ea + 32 + i * 16 ), 10 );

    uint32_t count = mode32 ? 8 : 16;
    for ( uint32_t i = 0; i < count; i++ )
        memcpy( &xregs[ i ], getmem( ea + 160 + i * 16 ), 16 );
    trace_fregs();
} //x87_fxrstor

void x64::x87_fxch( uint8_t offset ) // swap st(0) and st(i)
{
    float80_t tmp = peek_fp( 0 );
    float80_t other = peek_fp( offset );
    bool empty0 = x87_is_empty( 0 );
    bool emptyi = x87_is_empty( offset );
    if ( empty0 || emptyi ) // stack underflow. the masked response swaps in the indefinite NaN for an empty register
    {
        x87_set_flags( 1 );            // invalid, and C1 = 0 for underflow
        x87_fpu_status_word |= 0x40;   // stack fault
        if ( empty0 )
            tmp = f80_indefinite();
        if ( emptyi )
            other = f80_indefinite();
    }
    poke_fp( 0, other );
    poke_fp( offset, tmp );
} //x87_fxch

void x64::x87_fxam() // c3 c2 c0: 000 unsupported, 001 NaN, 010 normal, 011 infinity, 100 zero, 101 empty, 110 denormal
{
    float80_t f = peek_fp( 0 );
    uint16_t se = f80_sign_exponent( f );
    uint16_t e = se & 0x7fff;
    uint64_t s = f80_significand( f );
    bool c3, c2, c0;

    if ( x87_is_empty( 0 ) )
    {
        c3 = true; c2 = false; c0 = true;
    }
    else if ( 0 == e ) // zero or denormal
    {
        c3 = true; c2 = ( 0 != s ); c0 = false;
    }
    else if ( 0 == ( s >> 63 ) ) // unnormal, pseudo-NaN, or pseudo-infinity
    {
        c3 = false; c2 = false; c0 = false;
    }
    else if ( 0x7fff == e ) // infinity or NaN
    {
        c3 = false; c2 = ( 0 == ( s << 1 ) ); c0 = true;
    }
    else
    {
        c3 = false; c2 = true; c0 = false;
    }

    set_x87_status_c320( c3, c2, c0 );
    set_x87_status_c1( 0 != ( se & 0x8000 ) );
} //x87_fxam

// fprem and fprem1 divide the exact significands, so the remainder is exact and C0 C3 C1 get the low three bits of
// the quotient: Q2 Q1 Q0. When the exponents differ by 64 or more, the result is partial: like Intel and AMD CPUs,
// one step reduces the difference by 32 to 63 bits, sets C2, and clears C0 C3 C1. Software loops until C2 is clear.

void x64::x87_fprem( bool ieee )
{
    float80_t a = peek_fp( 0 );
    float80_t b = peek_fp( 1 );
    uint16_t sea = f80_sign_exponent( a );
    uint16_t seb = f80_sign_exponent( b );
    bool sign = ( 0 != ( sea & 0x8000 ) );
    int ea = sea & 0x7fff;
    int eb = seb & 0x7fff;
    uint64_t ma = f80_significand( a );
    uint64_t mb = f80_significand( b );

    x87_fpu_status_word &= ~0x4700; // C3 C2 C1 C0

    bool unsupported = ( 0 != ea && 0 == ( ma >> 63 ) ) || ( 0 != eb && 0 == ( mb >> 63 ) );
    if ( !unsupported && ( f80_is_nan_bits( a ) || f80_is_nan_bits( b ) ) )
    {
        x87_set_flags( ( f80_is_snan_bits( a ) || f80_is_snan_bits( b ) ) ? 1 : 0 );
        poke_fp( 0, handle_f80_math_nan( a, b ) );
        return;
    }

    bool a_inf = ( 0x7fff == ea );
    bool b_inf = ( 0x7fff == eb );
    if ( unsupported || a_inf || ( 0 == eb && 0 == mb ) ) // invalid: the dividend is infinite or the divisor is zero
    {
        x87_set_flags( 1 );
        poke_fp( 0, f80_indefinite() );
        return;
    }

    if ( f80_is_denormal_bits( a ) || f80_is_denormal_bits( b ) )
        x87_set_flags( 2 );
    else
        x87_set_flags( 0 );

    if ( b_inf || ( 0 == ea && 0 == ma ) ) // the result is the dividend
        return;

    // make both values m * 2^(e - 16383 - 63) with the top bit of m set. denormals get exponents below 1.

    if ( 0 == ea )
        ea = 1;
    while ( 0 == ( ma >> 63 ) )
    {
        ma <<= 1;
        ea--;
    }

    if ( 0 == eb )
        eb = 1;
    while ( 0 == ( mb >> 63 ) )
    {
        mb <<= 1;
        eb--;
    }

    int d = ea - eb;
    uint64_t rem;
    uint32_t q = 0; // the low bits of the quotient
    int er;         // rem is at the scale of 2^(er - 16383 - 63)
    bool complete = true;

    if ( d < 0 )
    {
        // |a| < |b|. fprem leaves a. fprem1 rounds the quotient to 1 when |a| is more than half of |b|
        if ( ! ( ieee && -1 == d && ma > mb ) )
            return;

        rem = mb - ( ma - mb ); // |b| - |a| at a's scale
        er = ea;
        q = 1;
        sign = !sign;
    }
    else
    {
        int steps = d;
        if ( d >= 64 )
        {
            steps = 32 + ( d % 32 );
            complete = false;
        }

        // long division of ma * 2^steps by mb
        if ( ma >= mb )
        {
            rem = ma - mb;
            q = 1;
        }
        else
            rem = ma;

        for ( int i = 0; i < steps; i++ )
        {
            bool carry = ( 0 != ( rem >> 63 ) );
            rem <<= 1;
            q <<= 1;
            if ( carry || rem >= mb )
            {
                rem -= mb;
                q |= 1;
            }
        }

        er = ea - steps;

        if ( ieee && complete ) // round the quotient to nearest even
        {
            uint64_t other = mb - rem;
            if ( rem > other || ( rem == other && ( q & 1 ) ) )
            {
                rem = other;
                q++;
                sign = !sign;
            }
        }
    }

    float80_t r;
    if ( 0 == rem )
        r = f80_pack( 0 != ( sea & 0x8000 ), 0, 0 ); // an exact zero has the dividend's sign
    else
    {
        while ( 0 == ( rem >> 63 ) )
        {
            rem <<= 1;
            er--;
        }

        if ( er <= 0 ) // a denormal. the bits shifted out are zero since the remainder is exact
        {
            int shift = 1 - er;
            rem = ( shift >= 64 ) ? 0 : ( rem >> shift );
            er = 0;
        }

        r = f80_pack( sign, (uint16_t) er, rem );
    }

    if ( complete )
    {
        set_x87_status_c0( 0 != ( q & 4 ) );
        set_x87_status_c3( 0 != ( q & 2 ) );
        set_x87_status_c1( 0 != ( q & 1 ) );
    }
    else
        set_x87_status_c2( true );

    poke_fp( 0, r );
} //x87_fprem

void x64::x87_fxtract() // st(0) becomes the exponent, then the significand in [1,2) is pushed
{
    float80_t x = peek_fp( 0 );
    uint16_t se = f80_sign_exponent( x );
    bool sign = ( 0 != ( se & 0x8000 ) );
    int e = se & 0x7fff;
    uint64_t s = f80_significand( x );
    float80_t exponent, significand;

    if ( f80_is_nan_bits( x ) )
    {
        x87_set_flags( f80_is_snan_bits( x ) ? 1 : 0 );
        exponent = significand = f80_pack( sign, 0x7fff, s | 0x4000000000000000 );
    }
    else if ( 0x7fff == e ) // infinity
    {
        x87_set_flags( 0 );
        exponent = f80_pack( false, 0x7fff, 0x8000000000000000 );
        significand = x;
    }
    else if ( 0 == s ) // zero: divide by zero, and the exponent is -infinity
    {
        x87_set_flags( 4 );
        exponent = f80_pack( true, 0x7fff, 0x8000000000000000 );
        significand = x;
    }
    else
    {
        x87_set_flags( ( 0 == e ) ? 2 : 0 );
        if ( 0 == e )
            e = 1;
        while ( 0 == ( s >> 63 ) )
        {
            s <<= 1;
            e--;
        }
        int64_to_ieee80( e - 16383, exponent.get_bytes() );
        significand = f80_pack( sign, 0x3fff, s );
    }

    poke_fp( 0, exponent );
    push_fp( significand );
} //x87_fxtract

bool x64::x87_trig_out_of_range() // fsin, fcos, fsincos, and fptan leave st(0) alone and set C2 when |st(0)| >= 2^63
{
    float80_t x = peek_fp( 0 );
    uint16_t e = f80_sign_exponent( x ) & 0x7fff;
    bool out = ( e >= 0x3fff + 63 && e != 0x7fff );
    set_x87_status_c2( out );
    return out;
} //x87_trig_out_of_range

float80_t x64::x87_fscale( float80_t a, float80_t b ) // a * 2^trunc(b)
{
    if ( f80_is_nan_bits( a ) || f80_is_nan_bits( b ) )
    {
        x87_set_flags( ( f80_is_snan_bits( a ) || f80_is_snan_bits( b ) ) ? 1 : 0 );
        return handle_f80_math_nan( a, b );
    }

    if ( do_f80_isinf( b ) )
    {
        bool neg = do_f80_signbit( b );
        bool a_zero = do_f80_iszero( a );
        bool a_inf = do_f80_isinf( a );
        if ( ( !neg && a_zero ) || ( neg && a_inf ) ) // 0 * 2^inf and inf * 2^-inf are invalid
        {
            x87_set_flags( 1 );
            return f80_indefinite();
        }
        if ( a_zero || a_inf )
            return a;
        bool sa = do_f80_signbit( a );
        return neg ? f80_pack( sa, 0, 0 ) : f80_pack( sa, 0x7fff, 0x8000000000000000 );
    }

    double t = do_f80_trunc( b ).getd();
    int n = ( t > 100000.0 ) ? 100000 : ( t < -100000.0 ) ? -100000 : (int) t; // beyond these, every result is 0 or infinity
    return do_f80_ldexp( a, n );
} //x87_fscale

void x64::x87_fbstp( uint64_t ea )
{
    float80_t f = pop_fp();
    int64_t val = 0;
    i80_to_i64_status status = ieee80_to_int64( f.get_bytes(), &val, (i80_round_mode) get_x87_rounding_mode() );
    uint8_t * p = (uint8_t *) getmem( ea );
    const int64_t largest = 999999999999999999; // 18 digits

    if ( I80I64_INVALID == status || I80I64_OVERFLOW == status || val > largest || val < -largest )
    {
        x87_set_flags( 1 );
        memset( p, 0, 7 ); // packed bcd indefinite
        p[ 7 ] = 0xc0;
        p[ 8 ] = 0xff;
        p[ 9 ] = 0xff;
        return;
    }

    x87_set_flags( ( I80I64_INEXACT == status ) ? 0x20 : 0 );
    memset( p, 0, 10 );
    if ( val < 0 || ( 0 == val && do_f80_signbit( f ) ) )
        p[ 9 ] = 0x80;
    if ( val < 0 )
        val = -val;
    for ( int b = 0; b <= 8; b++ )
    {
        p[ b ] = (uint8_t) ( ( val % 10 ) | ( ( ( val / 10 ) % 10 ) << 4 ) );
        val /= 100;
    }
} //x87_fbstp

#if NATIVE_X87_LONG_DOUBLE

    float80_t x64::x87_f2xm1( float80_t x )
    {
        long double a = x.getld(), r;
        uint16_t sw;
        NATIVE_X87_UNARY( "f2xm1" );
        x87_set_flags( sw );
        return f80_from_ld( r );
    } //x87_f2xm1

    float80_t x64::x87_fyl2xp1( float80_t x, float80_t y )
    {
        long double a = x.getld(), b = y.getld(), r;
        uint16_t sw;
        __asm__ __volatile__( "fnclex; fldt %3; fldt %2; fyl2xp1; fnstsw %1; fstpt %0"
                              : "=m"( r ), "=m"( sw ) : "m"( a ), "m"( b ) : "st", "st(1)", "memory" );
        x87_set_flags( sw );
        return f80_from_ld( r );
    } //x87_fyl2xp1

#else

    float80_t x64::x87_f2xm1( float80_t x ) // defined for -1 <= x <= 1
    {
        ext80 ex = ext80::from_bytes_le( x.get_bytes() );
        if ( ex.is_nan() )
        {
            x87_set_flags( ex.is_snan() ? 1 : 0 );
            return handle_f80_math_nan( x, x );
        }

        if ( ex.is_zero() ) // keeps the sign
        {
            x87_set_flags( 0 );
            return x;
        }

        uint16_t e = f80_sign_exponent( x ) & 0x7fff;
        if ( e > 0x3fff || ( e == 0x3fff && ex.sig > 0x8000000000000000ULL ) ) // |x| > 1 is outside the defined range
        {
            x87_set_flags( 0 );
            return do_f80_sub( do_f80_pow( f80_from_d( 2.0 ), x ), f80_from_d( 1.0 ) );
        }

        ext80::fp_control_guard guard( ext80::CW_PC_64, ext80::CW_RC_NEAR );
        ext80::clear_status();
        ext80 r = ext80::f2xm1_series( ex );

        x87_set_flags( ext80::get_status() ); // exceptions and C1 (rounded up)
        return ext80_to_float80_t( r );
    } //x87_f2xm1

    float80_t x64::x87_fyl2xp1( float80_t x, float80_t y ) // defined for |x| < 1 - sqrt( 2 ) / 2
    {
        ext80 ex = ext80::from_bytes_le( x.get_bytes() );
        ext80 ey = ext80::from_bytes_le( y.get_bytes() );
        if ( ex.is_nan() || ey.is_nan() )
        {
            x87_set_flags( ( ex.is_snan() || ey.is_snan() ) ? 1 : 0 );
            return handle_f80_math_nan( x, y );
        }

        ext80::fp_control_guard guard( ext80::CW_PC_64, ext80::CW_RC_NEAR );
        ext80::clear_status();
        ext80 r;
        // Largest extended significand below 1 - sqrt( 2 ) / 2 at exponent -2.
        if ( ex.exp > 0x3ffd || ( ex.exp == 0x3ffd && ex.sig > 0x95f619980c4336f7ULL ) )
        {
            // Outside the defined range. x <= -1, infinities and zero y take the ordinary arithmetic's special cases.
            bool special = ex.is_inf() || ( ex.sign && ex.exp >= 0x3fff ) || ey.is_zero() || ey.is_inf();
            r = special ? ey * ( ext80::make_one( false ) + ex ).log2() : ext80::fyl2xp1_wide( ex, ey );
        }
        else if ( ex.is_zero() || ey.is_zero() || ey.is_inf() )
            r = ex * ey;
        else
            r = ext80::fyl2xp1_series( ex, ey );

        x87_set_flags( ext80::get_status() ); // exceptions and C1 (rounded up)
        return ext80_to_float80_t( r );
    } //x87_fyl2xp1

#endif

float80_t x64::do_f80_add( float80_t a, float80_t b ) { return x87_binop( 0, a, b ); }
float80_t x64::do_f80_sub( float80_t a, float80_t b ) { return x87_binop( 1, a, b ); }
float80_t x64::do_f80_mul( float80_t a, float80_t b ) { return x87_binop( 2, a, b ); }
float80_t x64::do_f80_div( float80_t a, float80_t b ) { return x87_binop( 3, a, b ); }

float80_t x64::x87_sqrt( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        long double a = x.getld(), r;
        uint16_t sw;
        NATIVE_X87_UNARY( "fsqrt" );
        x87_set_flags( sw );
        return f80_from_ld( r );
    #else
        ext80::clear_status();
        ext80 r = ext80::sqrt( ext80::from_bytes_le( x.get_bytes() ) );
        x87_set_flags( ext80::get_status() );
        return ext80_to_float80_t( r );
    #endif
} //x87_sqrt

// frndint rounds to an integer in the control word's rounding mode. A NaN is made quiet, and a signaling one
// raises invalid. Precision is raised when the value changed, with C1 when its magnitude grew.

float80_t x64::x87_frndint( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        long double a = x.getld(), r;
        uint16_t sw;
        NATIVE_X87_UNARY( "frndint" );
        x87_set_flags( sw );
        return f80_from_ld( r );
    #else
        if ( f80_is_nan_bits( x ) )
        {
            x87_set_flags( f80_is_snan_bits( x ) ? ext80::SW_IE : 0 );
            return f80_from_parts( 0 != ( f80_sign_exponent( x ) & 0x8000 ), f80_significand( x ) | 0xc000000000000000 );
        }
        float80_t r = do_f80_round( x, x87_fpu_control_word & 0xc00 );
        ext80 ex = ext80::from_bytes_le( x.get_bytes() ).abs_self();
        ext80 er = ext80::from_bytes_le( r.get_bytes() ).abs_self();
        uint32_t fcc = ext80::compare( er, ex ); // 0: |r| > |x|, 2: equal
        uint16_t flags = f80_is_denormal_bits( x ) ? ext80::SW_DE : 0;
        if ( 2 != fcc )
            flags |= ext80::SW_PE | ( ( 0 == fcc ) ? ext80::SW_C1 : 0 );
        x87_set_flags( flags );
        return r;
    #endif
} //x87_frndint

template <typename T> T x64::do_fadd( T a, T b )
{
    T finite = a + b;
    if ( isfinite( finite ) ) // the common case. None of the special cases below apply.
        return finite;

    bool ainf = isinf( a );
    bool binf = isinf( b );

    if ( ainf && binf )
    {
        if ( signbit( a ) == signbit( b ) )
            return a;
        return (T) -MY_NAN;
    }

    if ( my_isnan( a ) || my_isnan( b ) )
        return handle_math_nan( a, b );

    if ( ainf )
        return a;

    if ( binf )
        return b;

    return a + b;
} //do_fadd

template <typename T> T x64::do_fsub( T a, T b )
{
    T finite = a - b;
    if ( isfinite( finite ) ) // the common case. None of the special cases below apply.
        return finite;

    if ( isinf( a ) && isinf( b ) )
    {
        if ( signbit( a ) != signbit( b ) )
            return a;
        return (T) -MY_NAN;
    }

    if ( my_isnan( a ) || my_isnan( b ) )
        return handle_math_nan( a, b );

    T result = a - b;
    if ( my_isnan( result ) ) // never return -NAN
        return (T) MY_NAN;

    return result;
} //do_fsub

template <typename T> T x64::do_fmul( T a, T b )
{
    T finite = a * b;
    if ( isfinite( finite ) ) // the common case. None of the special cases below apply.
        return finite;

    if ( my_isnan( a ) || my_isnan( b ) )
        return handle_math_nan( a, b );

    bool ainf = isinf( a );
    bool binf = isinf( b );
    bool azero = ( 0.0 == a );
    bool bzero = ( 0.0 == b );

    if ( ( ainf && bzero ) || ( azero && binf ) )
        return (T) -MY_NAN;

    if ( ainf || binf )
        return (T) set_double_sign( INFINITY, signbit( a ) != signbit( b ) );

    if ( azero || bzero )
        return (T) set_double_sign( 0.0, signbit( a ) != signbit( b ) );

    return a * b;
} //do_fmul

template <typename T> T x64::do_fdiv( T a, T b )
{
    T finite = a / b;
    if ( isfinite( finite ) ) // the common case. None of the special cases below apply.
        return finite;

    if ( my_isnan( a ) || my_isnan( b ) )
        return handle_math_nan( a, b );

    bool ainf = isinf( a );
    bool binf = isinf( b );
    bool azero = ( 0.0 == a );
    bool bzero = ( 0.0 == b );

    if ( ainf && binf )
        return (T) -MY_NAN;

    if ( azero && bzero )
        return (T) -MY_NAN;

    if ( ainf )
        return (T) set_double_sign( INFINITY, signbit( a ) != signbit( b ) );

    if ( binf || azero )
        return (T) set_double_sign( 0.0, signbit( a ) != signbit( b ) );

    return a / b;
} //do_fdiv

template <typename T> static T do_fsqrt( T a )
{
    if ( my_isnan( a ) )
        return quiet_nan( a );
    if ( a < 0 ) // the default NaN is negative on x86. -0 isn't less than 0, and its root is -0.
        return (T) -MY_NAN;
    return std::sqrt( a );
} //do_fsqrt

// SSE math follows MXCSR: its rounding mode (RC), flush to zero (FTZ) and denormals are zero (DAZ), and it sets
// MXCSR's sticky exception flags. The masked responses are emulated; unmasking an exception doesn't fault.
//
// The fast path is for round to nearest with ordinary operands and an ordinary result: well inside the normal
// range, so nothing overflows, underflows, is denormal or invalid, and FTZ and DAZ can't matter. Then only the
// precision flag can be raised, and an error-free transformation shows whether the result is exact. Once the
// sticky flag is set it isn't checked again. Everything else takes the slow path, which computes the exact result
// with integers and rounds it once. Not every host can change its rounding mode: m68 and sparc builds have no
// fesetround(), and it has no effect on math in guests of armos, rvos, and x32os. Invalid operations, division by
// zero, denormal operands, tininess and FTZ are decided here too: Arm's flush-to-zero mode differs from x86. It
// flushes inputs and results together, and it decides that a result is tiny before rounding, where x86 decides
// after rounding.

const uint32_t mxcsr_ie = 0x01;
const uint32_t mxcsr_de = 0x02;
const uint32_t mxcsr_ze = 0x04;
const uint32_t mxcsr_oe = 0x08;
const uint32_t mxcsr_ue = 0x10;
const uint32_t mxcsr_pe = 0x20;
const uint32_t mxcsr_daz = 0x40;
const uint32_t mxcsr_rc = 0x6000;
const uint32_t mxcsr_ftz = 0x8000;
const uint32_t mxcsr_nondefault_math = 0xe040; // DAZ, RC, FTZ

template <typename T> static T signed_zero( bool negative ) { return (T) set_double_sign( 0.0, negative ); }

template <typename T> struct fp_bits;
template <> struct fp_bits<float> { typedef uint32_t U; static const int mant = 23; static const uint32_t exp_mask = 0xff; };
template <> struct fp_bits<double> { typedef uint64_t U; static const int mant = 52; static const uint32_t exp_mask = 0x7ff; };

template <typename T> static inline typename fp_bits<T>::U fp_to_bits( T x )
{
    typename fp_bits<T>::U u;
    memcpy( &u, &x, sizeof( u ) );
    return u;
} //fp_to_bits

template <typename T> static inline uint32_t fp_biased_exponent( T x )
{
    return (uint32_t) ( fp_to_bits( x ) >> fp_bits<T>::mant ) & fp_bits<T>::exp_mask;
} //fp_biased_exponent

template <typename T> static inline bool fp_is_denormal( T x )
{
    return ( 0 == fp_biased_exponent( x ) ) && ( 0 != x );
} //fp_is_denormal

template <typename T> static inline bool fp_is_snan( T x )
{
    typedef typename fp_bits<T>::U U;
    const U quiet = (U) 1 << ( fp_bits<T>::mant - 1 );
    return my_isnan( x ) && ( 0 == ( fp_to_bits( x ) & quiet ) );
} //fp_is_snan

#if defined(__m68k__) && defined(__NEWLIB__)
// m68k/newlib exposes these functions in math.h without the C++ overloads.
namespace fp_math
{
    using ::copysign;
    using ::fma;
    using ::nextafter;
    inline float copysign( float x, float y ) { return ::copysignf( x, y ); }
    inline float nextafter( float x, float y ) { return ::nextafterf( x, y ); }
}
#else
namespace fp_math = std;
#endif

template <typename T> static T flush_denormal( T x )
{
    return fp_is_denormal( x ) ? fp_math::copysign( (T) 0, x ) : x;
} //flush_denormal

// True when x is finite, nonzero and in [2^(2 * mant + 4 - bias), max]. For operands and results in that range,
// the error terms below are exact: they can't underflow.

template <typename T> static always_inlined bool fp_is_ordinary( T x )
{
    const uint32_t low = 2 * fp_bits<T>::mant + 4;
    return ( fp_biased_exponent( x ) - low ) <= ( fp_bits<T>::exp_mask - 1 - low );
} //fp_is_ordinary

template <typename T> static always_inlined bool sum_is_inexact( T a, T b, T s )
{
    T bb = s - a; // TwoSum: s + error == a + b exactly when nothing overflows
    T error = ( a - ( s - bb ) ) + ( b - bb );
    return 0 != error;
} //sum_is_inexact

static always_inlined bool product_differs( double x, double y, double z ) { return 0 != fp_math::fma( x, y, -z ); }
static always_inlined bool product_differs( float x, float y, float z ) { return (double) x * (double) y != (double) z; } // exact in double

// A finite, nonzero value: sig * 2^(e - 63), with bit 63 of sig set. Bit 0 is also set if any lower bits were lost
// (round to odd). A float or double has at least 11 fewer bits, so rounding that to one is the same as rounding the
// exact value.

struct exact_fp
{
    bool sign;
    int32_t e;
    uint64_t sig;

    void normalize()
    {
        int lz = clz64( sig );
        sig <<= lz;
        e -= lz;
    } //normalize

    static exact_fp from_double( double d ) // every float is exactly a double
    {
        uint64_t x = double_to_bits( d );
        int32_t biased = (int32_t) ( ( x >> 52 ) & 0x7ff );
        exact_fp r;
        r.sign = ( 0 != ( x >> 63 ) );
        r.sig = ( x & 0x000fffffffffffff ) << 11;
        if ( biased )
            r.sig |= 0x8000000000000000;
        r.e = ( biased ? biased : 1 ) - DBL_EXP_BIAS;
        r.normalize();
        return r;
    } //from_double
};

static uint64_t shift_right_odd( uint64_t x, int32_t shift )
{
    if ( 0 == shift )
        return x;
    if ( shift > 63 )
        return ( 0 != x );
    return ( x >> shift ) | ( 0 != ( x << ( 64 - shift ) ) );
} //shift_right_odd

static bool exact_add( exact_fp a, exact_fp b, exact_fp & r ) // returns false if the sum is exactly 0
{
    if ( a.e < b.e || ( a.e == b.e && a.sig < b.sig ) )
    {
        exact_fp swap = a;
        a = b;
        b = swap;
    }

    uint64_t small = shift_right_odd( b.sig, a.e - b.e );
    r = a;
    if ( a.sign == b.sign )
    {
        r.sig = a.sig + small;
        if ( r.sig < a.sig ) // carry
        {
            r.sig = 0x8000000000000000 | ( r.sig >> 1 ) | ( r.sig & 1 );
            r.e++;
        }
        return true;
    }

    r.sig = a.sig - small;
    if ( 0 == r.sig )
        return false;
    r.normalize();
    return true;
} //exact_add

static exact_fp exact_mul( const exact_fp & a, const exact_fp & b )
{
    uint64_t al = (uint32_t) a.sig, ah = a.sig >> 32, bl = (uint32_t) b.sig, bh = b.sig >> 32;
    uint64_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    uint64_t mid = ( ll >> 32 ) + (uint32_t) lh + (uint32_t) hl;
    uint64_t hi = hh + ( lh >> 32 ) + ( hl >> 32 ) + ( mid >> 32 );
    uint64_t lo = ( mid << 32 ) | (uint32_t) ll;

    exact_fp r;
    r.sign = ( a.sign != b.sign );
    r.e = a.e + b.e + 1;
    if ( 0 == ( hi >> 63 ) )
    {
        hi = ( hi << 1 ) | ( lo >> 63 );
        lo <<= 1;
        r.e--;
    }
    r.sig = hi | ( 0 != lo );
    return r;
} //exact_mul

static exact_fp exact_div( const exact_fp & a, const exact_fp & b )
{
    exact_fp r;
    r.sign = ( a.sign != b.sign );
    r.e = a.e - b.e;
    r.sig = 0;
    uint64_t rem = a.sig >> 1, div = b.sig >> 1; // the low bits are 0. this leaves room to shift the remainder
    if ( rem < div )
    {
        rem <<= 1;
        r.e--;
    }
    for ( int i = 63; i >= 0; i-- )
    {
        if ( rem >= div )
        {
            rem -= div;
            r.sig |= ( (uint64_t) 1 ) << i;
        }
        rem <<= 1;
    }
    r.sig |= ( 0 != rem );
    return r;
} //exact_div

static exact_fp exact_sqrt( const exact_fp & a ) // a is positive
{
    // Find the root one bit at a time. 56 bits and a sticky bit are enough for a double, and everything fits in 64 bits.
    // The radicand is a.sig scaled to be in [1,4), two bits at a time, followed by zeroes.
    const int bits = 56;
    bool odd = ( 0 != ( a.e & 1 ) );
    uint64_t radicand = odd ? a.sig : ( a.sig >> 1 ); // the low bit is 0. The binary point is after the top two bits.
    uint64_t root = 0, rem = 0;
    for ( int i = 0; i < bits; i++ )
    {
        rem = ( rem << 2 ) | ( radicand >> 62 );
        radicand <<= 2;
        uint64_t trial = ( root << 2 ) | 1;
        root <<= 1;
        if ( rem >= trial )
        {
            rem -= trial;
            root |= 1;
        }
    }

    exact_fp r;
    r.sign = false;
    r.e = ( a.e - ( odd ? 1 : 0 ) ) / 2;
    r.sig = ( root << ( 64 - bits ) ) | ( 0 != rem || 0 != radicand );
    return r;
} //exact_sqrt

// Round to a float or double, once, then apply FTZ. Returns the MXCSR precision, underflow and overflow flags in
// raised. A result is tiny if it's below the smallest normal when rounded with an unbounded exponent; the rounding
// reports that for an inexact result, and an exact result is tiny when it's subnormal. FTZ flushes a tiny result to
// zero and raises underflow and precision.

template <typename T> static T round_exact( const exact_fp & x, uint32_t rc, bool ftz, uint32_t & raised )
{
    const bool is_float = ( sizeof( T ) == sizeof( float ) );
    const int p = is_float ? 24 : 53;
    const int ebits = is_float ? 8 : 11;
    const int32_t emin = is_float ? -126 : -1022;
    uint8_t ext[ 10 ];
    uint64_t bits = 0;
    unsigned flags = 0;
    u64_to_le( x.sig, ext );
    u16_to_le( (uint16_t) ( ( x.sign ? 0x8000 : 0 ) | ( x.e + EXT80_EXP_BIAS ) ), ext + 8 );
    ieee80_round_to_ieee_flags( ext, p, ebits, (i80_round_mode) rc, &bits, &flags );
    raised = flags & ( mxcsr_pe | mxcsr_ue | mxcsr_oe );

    bool tiny = ( 0 != ( flags & mxcsr_ue ) ) || ( 0 == ( flags & mxcsr_pe ) && x.e < emin );
    if ( ftz && tiny )
    {
        raised = mxcsr_ue | mxcsr_pe;
        return signed_zero<T>( x.sign );
    }

    T result;
    if ( is_float )
    {
        uint32_t b32 = (uint32_t) bits;
        memcpy( &result, &b32, sizeof( result ) );
    }
    else
        memcpy( &result, &bits, sizeof( result ) );
    return result;
} //round_exact

template <typename T> T x64::sse_compute( uint8_t op, T a, T b )
{
    switch ( op )
    {
        case sse_op_add: return do_fadd( a, b );
        case sse_op_sub: return do_fsub( a, b );
        case sse_op_mul: return do_fmul( a, b );
        case sse_op_div: return do_fdiv( a, b );
        default: return do_fsqrt( a );
    }
} //sse_compute

template <typename T> X64_DISPATCH_HELPER T x64::sse_math( uint8_t op, T a, T b )
{
    if ( 0 == ( mxcsr & mxcsr_rc ) )
    {
        T r = sse_compute( op, a, b );
        bool ordinary = ( sse_op_sqrt == op ) ? ( fp_is_ordinary( a ) && !signbit( a ) && fp_is_ordinary( r ) )
                                              : ( fp_is_ordinary( a ) && fp_is_ordinary( b ) && fp_is_ordinary( r ) );
        if ( ordinary )
        {
            if ( 0 == ( mxcsr & mxcsr_pe ) )
            {
                bool inexact;
                switch ( op )
                {
                    case sse_op_add: inexact = sum_is_inexact( a, b, r ); break;
                    case sse_op_sub: inexact = sum_is_inexact( a, -b, r ); break;
                    case sse_op_mul: inexact = product_differs( a, b, r ); break;
                    case sse_op_div: inexact = product_differs( r, b, a ); break;
                    default: inexact = product_differs( r, r, a ); break;
                }
                if ( inexact )
                    mxcsr |= mxcsr_pe;
            }
            return r;
        }
    }
    return sse_math_slow( op, a, b );
} //sse_math

template <typename T> T x64::sse_math_slow( uint8_t op, T a, T b )
{
    if ( sse_op_sqrt == op )
        b = a;

    if ( my_isnan( a ) || my_isnan( b ) ) // a NaN operand raises only invalid, for a signaling NaN
    {
        if ( fp_is_snan( a ) || fp_is_snan( b ) )
            mxcsr |= mxcsr_ie;
        return sse_compute( op, a, b );
    }

    uint32_t flags = 0;
    if ( fp_is_denormal( a ) || fp_is_denormal( b ) )
    {
        if ( mxcsr & mxcsr_daz )
        {
            a = flush_denormal( a );
            b = flush_denormal( b );
        }
        else
            flags |= mxcsr_de;
    }

    bool ainf = isinf( a ), binf = isinf( b ), azero = ( 0 == a ), bzero = ( 0 == b );
    bool invalid = false, divide_by_zero = false;
    switch ( op )
    {
        case sse_op_add: invalid = ainf && binf && ( signbit( a ) != signbit( b ) ); break;
        case sse_op_sub: invalid = ainf && binf && ( signbit( a ) == signbit( b ) ); break;
        case sse_op_mul: invalid = ( ainf && bzero ) || ( azero && binf ); break;
        case sse_op_div: invalid = ( ainf && binf ) || ( azero && bzero ); divide_by_zero = bzero && !azero && !ainf; break;
        default: invalid = signbit( a ) && !azero; break;
    }
    if ( invalid || divide_by_zero ) // these take precedence over a denormal operand
    {
        mxcsr |= invalid ? mxcsr_ie : mxcsr_ze;
        return sse_compute( op, a, b );
    }

    uint32_t rc = ( mxcsr >> 13 ) & 3;
    bool ftz = ( 0 != ( mxcsr & mxcsr_ftz ) );
    bool sum = ( sse_op_add == op || sse_op_sub == op );
    T result;
    if ( ainf || binf ) // exact
        result = sse_compute( op, a, b );
    else if ( azero || bzero )
    {
        result = sse_compute( op, a, b ); // exact: zero, or the other operand of a sum
        if ( sum && azero && bzero ) // zeroes with different signs add to +0, except when rounding down
        {
            if ( 1 == rc && ( signbit( a ) || ( signbit( b ) != ( sse_op_sub == op ) ) ) )
                result = signed_zero<T>( true );
        }
        else if ( ftz && fp_is_denormal( result ) ) // a sum that's a denormal operand is tiny
        {
            result = signed_zero<T>( signbit( result ) );
            flags |= mxcsr_ue | mxcsr_pe;
        }
    }
    else
    {
        exact_fp x = exact_fp::from_double( (double) a );
        exact_fp y = exact_fp::from_double( (double) b );
        exact_fp r;
        uint32_t raised = 0;
        if ( sum )
        {
            if ( sse_op_sub == op )
                y.sign = !y.sign;
            if ( exact_add( x, y, r ) )
                result = round_exact<T>( r, rc, ftz, raised );
            else
                result = signed_zero<T>( 1 == rc ); // an exact zero sum is -0 only when rounding down
        }
        else
        {
            if ( sse_op_mul == op )
                r = exact_mul( x, y );
            else if ( sse_op_div == op )
                r = exact_div( x, y );
            else
                r = exact_sqrt( x );
            result = round_exact<T>( r, rc, ftz, raised );
        }
        flags |= raised;
    }
    mxcsr |= flags;
    return result;
} //sse_math_slow

float x64::sse_cvtsd2ss( double d )
{
    // The fast path: round to nearest, and d is well inside the float normal range, so only precision can be raised
    if ( 0 == ( mxcsr & mxcsr_rc ) && ( fp_biased_exponent( d ) - ( 1023 - 125 ) ) <= ( 2 * 126 - 2 ) )
    {
        float f = (float) d;
        if ( (double) f != d )
            mxcsr |= mxcsr_pe;
        return f;
    }

    if ( my_isnan( d ) )
    {
        if ( fp_is_snan( d ) )
            mxcsr |= mxcsr_ie;
        return double_to_float( quiet_nan( d ) );
    }
    if ( isinf( d ) || 0 == d )
        return (float) d;

    uint32_t flags = 0;
    if ( fp_is_denormal( d ) )
    {
        if ( mxcsr & mxcsr_daz )
            return fp_math::copysign( 0.0f, (float) d );
        flags |= mxcsr_de;
    }

    uint32_t raised = 0;
    float r = round_exact<float>( exact_fp::from_double( d ), ( mxcsr >> 13 ) & 3, 0 != ( mxcsr & mxcsr_ftz ), raised );
    mxcsr |= flags | raised;
    return r;
} //sse_cvtsd2ss

// cvtss2sd and cvtps2pd are exact. A signaling NaN raises invalid and a denormal raises denormal, or with DAZ
// converts as zero.

double x64::sse_cvtss2sd( float f )
{
    if ( my_isnan( f ) )
    {
        if ( fp_is_snan( f ) )
            mxcsr |= mxcsr_ie;
        return float_to_double( quiet_nan( f ) );
    }
    if ( fp_is_denormal( f ) )
    {
        if ( mxcsr & mxcsr_daz )
            return fp_math::copysign( 0.0, (double) f );
        mxcsr |= mxcsr_de;
    }
    return (double) f;
} //sse_cvtss2sd

// Conversions to integers raise invalid for NaNs and values out of range, and precision when the value had a
// fraction. DAZ makes a denormal an exact zero.

template <typename T, typename F> T x64::sse_to_int( F x, uint8_t rm )
{
    if ( ( mxcsr & mxcsr_daz ) && fp_is_denormal( x ) )
        return 0;
    double d = (double) x;
    T i = round_i_from_double<T>( d, rm );
    if ( std::numeric_limits<T>::min() == i && (double) std::numeric_limits<T>::min() != round_double_from_double( d, rm ) )
        mxcsr |= mxcsr_ie; // the indefinite integer for a NaN or a value out of range
    else if ( (double) i != d )
        mxcsr |= mxcsr_pe;
    return i;
} //sse_to_int

// comisd and comiss raise invalid for any NaN, and ucomisd and ucomiss only for a signaling NaN. cmpps and its
// relatives raise invalid for a quiet NaN only with a signaling predicate, and min and max for any NaN. Each
// raises denormal for a denormal operand when there's no NaN. With DAZ, denormal operands are zeros, even beside a
// NaN: minsd of a NaN and a denormal returns +0.

template <typename T> void x64::sse_compare_operands( T & a, T & b, bool quiet_nan_is_invalid )
{
    if ( mxcsr & mxcsr_daz )
    {
        a = flush_denormal( a );
        b = flush_denormal( b );
    }

    if ( my_isnan( a ) || my_isnan( b ) )
    {
        if ( quiet_nan_is_invalid || fp_is_snan( a ) || fp_is_snan( b ) )
            mxcsr |= mxcsr_ie;
    }
    else if ( fp_is_denormal( a ) || fp_is_denormal( b ) )
        mxcsr |= mxcsr_de;
} //sse_compare_operands

template <typename T> T x64::sse_min( T a, T b )
{
    sse_compare_operands( a, b, true );
    return do_fmin( a, b );
} //sse_min

template <typename T> T x64::sse_max( T a, T b )
{
    sse_compare_operands( a, b, true );
    return do_fmax( a, b );
} //sse_max

// cvtsi2sd, cvtsi2ss and cvtdq2ps round in the MXCSR rounding mode and raise precision when they round. The host
// rounds to nearest, and a result on the wrong side of the integer moves one step toward it.

template <typename T> T x64::sse_from_int( int64_t v )
{
    T r = (T) v;
    int cmp; // the sign of r - v
    if ( r >= (T) 9223372036854775808.0 ) // 2^63
        cmp = 1;
    else
    {
        int64_t i = (int64_t) r;
        cmp = ( i > v ) - ( i < v );
    }
    if ( 0 == cmp )
        return r;

    mxcsr |= mxcsr_pe;
    switch ( ( mxcsr >> 13 ) & 3 )
    {
        case 1: if ( cmp > 0 ) r = fp_math::nextafter( r, -std::numeric_limits<T>::infinity() ); break; // down
        case 2: if ( cmp < 0 ) r = fp_math::nextafter( r, std::numeric_limits<T>::infinity() ); break;  // up
        case 3: if ( ( v > 0 ) == ( cmp > 0 ) ) r = fp_math::nextafter( r, (T) 0 ); break;               // toward zero
        default: break;
    }
    return r;
} //sse_from_int

// Predicates 1, 2, 5, 6 of cmpps and the like signal on a quiet NaN, and VEX adds 9, 10, 13, 14, 16, 19, 20, 23,
// 24, 27, 28 and 31.

static inline bool cmp_predicate_signals( uint8_t predicate )
{
    return 0 != ( ( 0x99996666u >> ( predicate & 31 ) ) & 1 );
} //cmp_predicate_signals

// x87 stores to m32fp and m64fp round once, in the x87 rounding mode. Converting through double would round to
// nearest, and would round a float twice. A NaN keeps the top of its significand and is made quiet; a signaling
// NaN raises invalid.

double x64::x87_to_m64( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        long double a = x.getld();
        double r;
        uint16_t sw;
        native_x87_store( a, r, sw );
        x87_set_flags( sw );
        return r;
    #else
        uint64_t bits;
        unsigned flags = 0;
        if ( f80_is_nan_bits( x ) )
        {
            flags = f80_is_snan_bits( x ) ? ext80::SW_IE : 0;
            bits = ( (uint64_t) ( f80_sign_exponent( x ) >> 15 ) << 63 ) | 0x7ff8000000000000 |
                   ( ( f80_significand( x ) >> 11 ) & 0x000fffffffffffff );
        }
        else if ( !ieee80_round_to_ieee_flags( x.get_bytes(), 53, 11, (i80_round_mode) get_x87_rounding_mode(), &bits, &flags ) )
        {
            x87_set_flags( 0 );
            return x.getd(); // infinity or zero
        }
        x87_set_flags( (uint16_t) flags );
        double d;
        memcpy( &d, &bits, sizeof( d ) );
        return d;
    #endif
} //x87_to_m64

float x64::x87_to_m32( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        long double a = x.getld();
        float r;
        uint16_t sw;
        native_x87_store( a, r, sw );
        x87_set_flags( sw );
        return r;
    #else
        uint64_t bits;
        unsigned flags = 0;
        if ( f80_is_nan_bits( x ) )
        {
            flags = f80_is_snan_bits( x ) ? ext80::SW_IE : 0;
            bits = ( (uint64_t) ( f80_sign_exponent( x ) >> 15 ) << 31 ) | 0x7fc00000 | ( ( f80_significand( x ) >> 40 ) & 0x7fffff );
        }
        else if ( !ieee80_round_to_ieee_flags( x.get_bytes(), 24, 8, (i80_round_mode) get_x87_rounding_mode(), &bits, &flags ) )
        {
            x87_set_flags( 0 );
            return x.getf(); // infinity or zero
        }
        x87_set_flags( (uint16_t) flags );
        uint32_t b32 = (uint32_t) bits;
        float f;
        memcpy( &f, &b32, sizeof( f ) );
        return f;
    #endif
} //x87_to_m32

// fist and fistp round in the x87 rounding mode, and fisttp truncates. They convert the 80-bit value directly:
// going through double would round values that have more than 53 significant bits. NaNs, infinities and values
// out of range store the integer indefinite value and raise invalid. Otherwise a fraction raises precision, with
// C1 when the magnitude was rounded up.

template <typename T> T x64::x87_to_int( float80_t x, bool truncate )
{
    #if NATIVE_X87_LONG_DOUBLE
        long double a = x.getld();
        T r;
        uint16_t sw;
        native_x87_store_int( a, r, sw, truncate );
        x87_set_flags( sw );
        return r;
    #else
        int64_t i = 0;
        int up = 0;
        i80_round_mode rm = truncate ? I80_RTZ : (i80_round_mode) get_x87_rounding_mode();
        i80_to_i64_status status = ieee80_to_int64_up( x.get_bytes(), &i, rm, &up );
        if ( I80I64_INVALID == status || I80I64_OVERFLOW == status ||
             i < std::numeric_limits<T>::min() || i > std::numeric_limits<T>::max() )
        {
            x87_set_flags( ext80::SW_IE );
            return std::numeric_limits<T>::min();
        }
        x87_set_flags( ( I80I64_INEXACT == status ) ? (uint16_t) ( ext80::SW_PE | ( up ? ext80::SW_C1 : 0 ) ) : 0 );
        return (T) i;
    #endif
} //x87_to_int

// fld m32fp and m64fp: a signaling NaN is made quiet and raises invalid, and a denormal raises denormal. The math
// instructions with memory operands raise denormal for a denormal operand too, but keep a signaling NaN for the
// operation to see.

float80_t x64::x87_load_m32( uint32_t x )
{
    bool nan = ( 0x7f800000 == ( x & 0x7f800000 ) ) && ( 0 != ( x & 0x007fffff ) );
    if ( nan )
    {
        x87_set_flags( ( 0 == ( x & 0x00400000 ) ) ? 1 : 0 );
        x |= 0x00400000;
    }
    else
        x87_set_flags( ( 0 == ( x & 0x7f800000 ) && 0 != ( x & 0x007fffff ) ) ? 2 : 0 );
    return f80_from_m32( x );
} //x87_load_m32

float80_t x64::x87_load_m64( uint64_t x )
{
    bool nan = ( 0x7ff0000000000000 == ( x & 0x7ff0000000000000 ) ) && ( 0 != ( x & 0x000fffffffffffff ) );
    if ( nan )
    {
        x87_set_flags( ( 0 == ( x & 0x0008000000000000 ) ) ? 1 : 0 );
        x |= 0x0008000000000000;
    }
    else
        x87_set_flags( ( 0 == ( x & 0x7ff0000000000000 ) && 0 != ( x & 0x000fffffffffffff ) ) ? 2 : 0 );
    return f80_from_m64( x );
} //x87_load_m64

float80_t x64::x87_operand_m32( uint32_t x )
{
    if ( 0 == ( x & 0x7f800000 ) && 0 != ( x & 0x007fffff ) )
        x87_fpu_status_word |= 2;
    return f80_from_m32( x );
} //x87_operand_m32

float80_t x64::x87_operand_m64( uint64_t x )
{
    if ( 0 == ( x & 0x7ff0000000000000 ) && 0 != ( x & 0x000fffffffffffff ) )
        x87_fpu_status_word |= 2;
    return f80_from_m64( x );
} //x87_operand_m64

// fcom, fcomi, ftst and ficom raise invalid for any NaN, and fucom and fucomi only for a signaling NaN. Each raises
// denormal for a denormal operand when there's no NaN, and clears C1.

uint32_t x64::x87_compare( float80_t a, float80_t b, bool quiet_nan_is_invalid )
{
    uint16_t flags = 0;
    if ( f80_is_nan_bits( a ) || f80_is_nan_bits( b ) )
    {
        if ( quiet_nan_is_invalid || f80_is_snan_bits( a ) || f80_is_snan_bits( b ) )
            flags = 1;
    }
    else if ( f80_is_denormal_bits( a ) || f80_is_denormal_bits( b ) )
        flags = 2;
    x87_set_flags( flags );
    return compare_f80_floating( a, b );
} //x87_compare

const uint8_t ccB = 2;
const uint8_t ccNB = 3;
const uint8_t ccE = 4;
const uint8_t ccNE = 5;
const uint8_t ccBE = 6;
const uint8_t ccNBE = 7;
const uint8_t ccU = 10;
const uint8_t ccNU = 11;

bool x64::check_condition( uint8_t condition )
{
    assert( condition < 16 );
    switch( condition )
    {                                                           //                   hints:
        case 0:  return flag_o();                               // jo                o = overflow
        case 1:  return !flag_o();                              // jno               n = not
        case 2:  return flag_c();                               // jb / jnae / jc    b = below, ae = above or equal, c = carry. Unsigned here
        case 3:  return !flag_c();                              // jnb / jae / jnc
        case 4:  return flag_z();                               // je / jz           e = equal, z = zero
        case 5:  return !flag_z();                              // jne / jnz
        case 6:  return flag_c() || flag_z();                   // jbe / jna
        case 7:  return !flag_c() && !flag_z();                 // jnbe / ja
        case 8:  return flag_s();                               // js                s = signed
        case 9:  return !flag_s();                              // jns
        case 10: return flag_p();                               // jp / jpe          p / pe = parity even
        case 11: return !flag_p();                              // jnp / jpo         po = parity odd
        case 12: return ( flag_s() != flag_o() );               // jl / jnge         l = less than, nge = not greater than or equal. Signed here
        case 13: return ( flag_s() == flag_o() );               // jnl / jge
        case 14: return flag_z() || ( flag_s() != flag_o() );   // jle / jng         le = less than or equal, ng = not greather than
        default: return !flag_z() && ( flag_s() == flag_o()  ); // jnle / jg         must be 15, but to work around a bogus compiler warning
    }
} //check_condition

const uint32_t fccG = 0;   // greater than floating condition code
const uint32_t fccL = 1;   // less than
const uint32_t fccE = 2;   // equal
const uint32_t fccU = 3;   // unordered

static const char * fcc_names[4] = { "equal", "less", "greater", "unordered" };

template <typename T> inline uint32_t x64::compare_floating( T a, T b )
{
    #if 0 // defined( __clang__ ) // clang compares long doubles that are infinite incorrectly

        tracer.Trace( "a %lf (nan %u, inf %u, subnormal %u), b %lf (nan %u, inf %u, subnormal %u)\n",
                      (double) a, my_isnan( a ), my_isinf( a ), my_issubnormal( a ),
                      (double) b, my_isnan( b ), my_isinf( b ), my_issubnormal( b ) );

    #endif

    if ( my_isnan( a ) || my_isnan( b ) )
        return fccU;

    if ( a == b )
        return fccE;
    if ( a < b )
        return fccL;
    if ( a > b )
        return fccG;

    return fccU;
} //compare_floating

inline uint32_t x64::compare_f80_floating( float80_t a, float80_t b )
{
    #if NATIVE_X87_LONG_DOUBLE
        return compare_floating( a.getld(), b.getld() );
    #else
        ext80 ea = ext80::from_bytes_le( a.get_bytes() );
        ext80 eb = ext80::from_bytes_le( b.get_bytes() );
        return ext80::compare( ea, eb );
    #endif
} //compare_f80_floating

void x64::set_x87_status_compare( uint32_t fcc )
{
    if ( fccG == fcc )
        set_x87_status_c320( false, false, false );
    else if ( fccL == fcc )
        set_x87_status_c320( false, false, true );
    else if ( fccE == fcc )
        set_x87_status_c320( true, false, false );
    else
        set_x87_status_c320( true, true, true );
} //set_x87_status_compare

// match table 3-1 comparison predicates for cmppd and cmpps instructions

static const bool floating_comparison_results[ 32 ][ 4 ] =                  // G      L      E      U
{
    /* EQ_OQ (EQ)  0H  Equal (ordered, non-signaling) */                    {  false, false, true,  false },
    /* LT_OS (LT)  1H  Less-than (ordered, signaling) */                    {  false, true,  false, false },
    /* LE_OS (LE)  2H  Less-than-or-equal (ordered, signaling) */           {  false, true,  true,  false },
    /* UNORD_Q (UNORD) 3H  Unordered (non-signaling) */                     {  false, false, false, true },
    /* NEQ_UQ (NEQ)    4H  Not-equal (unordered, non-signaling) */          {  true,  true,  false, true },
    /* NLT_US (NLT)    5H  Not-less-than (unordered, signaling) */          {  true,  false, true,  true },
    /* NLE_US (NLE)    6H  Not-less-than-or-equal (unordered, signaling) */ {  true,  false, false, true },
    /* ORD_Q (ORD) 7H  Ordered (non-signaling) */                           {  true,  true,  true,  false },
    /* EQ_UQ   8H  Equal (E) (unordered, non-signaling) */                  {  false, false, true,  true },
    /* NGE_US (NGE) 9H  Not-greater-than-or-equal (unordered, signaling) */ {  false, true,  false, true },
    /* NGT_US (NGT)    AH  Not-greater-than (unordered, signaling) */       {  false, true,  true,  true },
    /* FALSE_OQ(FALSE) BH  False (ordered, non-signaling) */                {  false, false, false, false },
    /* NEQ_OQ  CH (NE)  Not-equal (ordered, non-signaling) */               {  true,  true,  false, false },
    /* GE_OS (GE)  DH  Greater-than-or-equal (ordered, signaling) */        {  true,  false, true,  false },
    /* GT_OS (GT)  EH  Greater-than (ordered, signaling) */                 {  true,  false, false, false },
    /* TRUE_UQ(TRUE)   FH  True (unordered, non-signaling) */               {  true,  true,  true,  true },
    /* EQ_OS   10H Equal (ordered, signaling) */                            {  false, false, true,  false },
    /* LT_OQ   11H Less-than (ordered, nonsignaling) */                     {  false, true,  false, false },
    /* LE_OQ   12H Less-than-or-equal (ordered, nonsignaling) */            {  false, true,  true,  false },
    /* UNORD_S 13H Unordered (signaling) */                                 {  false, false, false, true },
    /* NEQ_US  14H Not-equal (unordered, signaling) */                      {  true,  true,  false, true },
    /* NLT_UQ  15H Not-less-than (unordered, nonsignaling) */               {  true,  false, true,  true },
    /* NLE_UQ  16H Not-less-than-or-equal (unordered, nonsignaling) */      {  true,  false, false, true },
    /* ORD_S   17H Ordered (signaling) */                                   {  true,  true,  true,  false },
    /* EQ_US   18H Equal (unordered, signaling) */                          {  false, false, true,  true },
    /* NGE_UQ  19H Not-greater-than-or-equal (unordered, non-signaling) */  {  false, true,  false, true },
    /* NGT_UQ  1AH Not-greater-than (unordered, nonsignaling) */            {  false, true,  true,  true },
    /* FALSE_OS    1BH False (ordered, signaling) */                        {  false, false, false, false },
    /* NEQ_OS  1CH Not-equal (ordered, signaling) */                        {  true,  true,  false, false },
    /* GE_OQ   1DH Greater-than-or-equal (ordered, nonsignaling) */         {  true,  false, true,  false },
    /* GT_OQ   1EH Greater-than (ordered, nonsignaling) */                  {  true,  false, false, false },
    /* TRUE_US 1FH True (unordered, signaling) */                           {  true,  true,  true,  true }
};

template <typename T> inline bool x64::floating_comparison_true( T a, T b, uint8_t predicate )
{
    sse_compare_operands( a, b, cmp_predicate_signals( predicate ) );
    uint32_t fcc = compare_floating( a, b );
    assert( fcc < 4 );
    return floating_comparison_results[ predicate & 0x1f ][ fcc ];
} //floating_comparison_true

template <typename T> uint32_t x64::sse_comi( T a, T b, bool quiet_nan_is_invalid )
{
    sse_compare_operands( a, b, quiet_nan_is_invalid );
    return compare_floating( a, b );
} //sse_comi

inline bool x64::floating_f80_comparison_true( float80_t a, float80_t b, uint8_t predicate )
{
    uint32_t fcc = compare_f80_floating( a, b );
    assert( fcc < 4 );
    return floating_comparison_results[ predicate & 0x1f ][ fcc ];
} //floating_f80_comparison_true

void x64::set_eflags_from_fcc( uint32_t fcc )
{
    setflag_o( false );
    setflag_a( false );
    setflag_s( false );

    if ( fccU == fcc )
    {
        setflag_z( true );
        setflag_p( true );
        setflag_c( true );
        return;
    }
    if ( fccG == fcc )
    {
        setflag_z( false );
        setflag_p( false );
        setflag_c( false );
        return;
    }
    if ( fccL == fcc )
    {
        setflag_z( false );
        setflag_p( false );
        setflag_c( true );
        return;
    }

    assert( fccE == fcc );
    setflag_z( true );
    setflag_p( false );
    setflag_c( false );
} //set_eflags_from_fcc

#ifdef X64_FAST_TIER

/*
    The fast tier: a compact interpreter loop for the instructions that dominate most apps. It's purely an optimization.

    run() calls run_fast(), which executes instructions until it reaches one it doesn't implement. It then stores rip and
    rflags and returns so run() can execute that one instruction (and report it if it's invalid), after which the fast tier resumes.
    Only run() handles tracing, ending emulation, and syscalls, so g_State can't change while the fast tier is running.

    It's faster than the main loop for these reasons:
        * rip lives in a host register as a host pointer. In the main loop each instruction waits on prior stores to the rip member.
        * Arithmetic flags are lazy. Most are overwritten before they're read, so just remember the operands. See lazy_flags.
        * Operand width is resolved by the switch because REX.W is folded into the opcode.
        * Instructions are decoded into locals instead of the _rm, _reg, _mod, _sib*, _rex, and _prefix members.

    There is nothing here that isn't also in run(). To add an instruction, implement it there first. Build with -DX64_NO_FAST_TIER
    to check whether the fast tier is responsible for a bug. Debug builds don't use it, so they validate memory references and
    the stack for every instruction.
*/

// Guest memory and immediate values are little-endian and may be unaligned

#ifdef TARGET_BIG_ENDIAN
    static always_inlined uint8_t guest_endian( uint8_t x ) { return x; }
    static always_inlined uint16_t guest_endian( uint16_t x ) { return flip_endian16( x ); }
    static always_inlined uint32_t guest_endian( uint32_t x ) { return flip_endian32( x ); }
    static always_inlined uint64_t guest_endian( uint64_t x ) { return flip_endian64( x ); }
#else
    template <typename T> static always_inlined T guest_endian( T x ) { return x; }
#endif

template <typename T> static always_inlined T ld( const uint8_t * p ) { T x; memcpy( &x, p, sizeof( x ) ); return guest_endian( x ); }
template <typename T> static always_inlined void st( uint8_t * p, T x ) { x = guest_endian( x ); memcpy( p, &x, sizeof( x ) ); }

// consume an immediate value from the instruction stream

template <typename T> static always_inlined T fetch( uint8_t * & ip ) { T x = ld<T>( ip ); ip += sizeof( T ); return x; }

// imm32 for 64-bit operands is sign-extended. Other operands have immediates of their own width.

template <typename T> static always_inlined T fetch_imm( uint8_t * & ip ) { return fetch<T>( ip ); }
template <> always_inlined uint64_t fetch_imm<uint64_t>( uint8_t * & ip ) { return (uint64_t) (int64_t) (int32_t) fetch<uint32_t>( ip ); }
template <typename T> struct imm_size { static const int value = ( 8 == sizeof( T ) ) ? 4 : (int) sizeof( T ); };

// Operands are shifted left so their sign bit is bit 63. That makes evaluation of every flag but A and P independent of width.

enum lazy_kind
{
    lazyNone = 0,   // rflags is current
    lazySub,        // a - b. Also and/or/xor/test as result - 0, which clears C, O, and A
    lazyAdd,        // a + b
    lazyInc,        // a + 1. b is the carry flag, which isn't modified
    lazyDec,        // a - 1. b is the carry flag, which isn't modified
    lazyShl,        // a is the value shifted by all but the last bit, b is the result
    lazyShr,        // ditto, and for sar
};

struct lazy_flags
{
    uint32_t kind;
    uint32_t sh;    // 64 - operand width in bits
    uint64_t a;
    uint64_t b;

    template <typename T> always_inlined void set( lazy_kind k, T a_, T b_ )
    {
        kind = k;
        sh = 64 - 8 * (uint32_t) sizeof( T );
        a = (uint64_t) a_ << sh;
        b = (uint64_t) b_ << sh;
    } //set

    template <typename T> always_inlined void set_incdec( lazy_kind k, T a_, bool carry )
    {
        kind = k;
        sh = 64 - 8 * (uint32_t) sizeof( T );
        a = (uint64_t) a_ << sh;
        b = carry;
    } //set_incdec
};

not_inlined uint64_t x64::lazy_rflags( uint32_t kind, uint32_t sh, uint64_t a, uint64_t b, uint64_t flags )
{
    uint64_t result, c, o, aux;

    switch ( kind )
    {
        case lazySub:
            result = a - b;
            c = ( a < b );
            o = ( a ^ b ) & ( a ^ result );
            aux = a ^ b ^ result;
            break;
        case lazyAdd:
            result = a + b;
            c = ( result < a );
            o = ~( a ^ b ) & ( a ^ result );
            aux = a ^ b ^ result;
            break;
        case lazyInc:
        {
            uint64_t one = 1ull << sh;
            result = a + one;
            c = b;
            o = ~a & result;
            aux = a ^ one ^ result;
            break;
        }
        case lazyDec:
        {
            uint64_t one = 1ull << sh;
            result = a - one;
            c = b;
            o = a & ~result;
            aux = a ^ one ^ result;
            break;
        }
        case lazyShl:
            result = b;
            c = a >> 63;
            o = a ^ b;
            aux = 0;
            break;
        case lazyShr:
            result = b;
            c = ( a >> sh ) & 1;
            o = a ^ b;
            aux = 0;
            break;
        default:
            return flags;
    }

    return ( flags & ~(uint64_t) 0x8d5 ) | c | parity_flag( result >> sh ) | ( ( aux >> sh ) & 0x10 ) |
           ( ( 0 == result ) ? 0x40 : 0 ) | ( ( result >> 63 ) << 7 ) | ( ( o >> 63 ) << 11 );
} //lazy_rflags

// make rflags current

always_inlined void x64::settle_flags( lazy_flags & lf )
{
    if ( lazyNone != lf.kind )
    {
        rflags = lazy_rflags( lf.kind, lf.sh, lf.a, lf.b, rflags );
        lf.kind = lazyNone;
    }
} //settle_flags

always_inlined bool x64::lazy_carry( lazy_flags & lf )
{
    if ( lazySub == lf.kind )
        return ( lf.a < lf.b );
    settle_flags( lf );
    return flag_c();
} //lazy_carry

always_inlined bool x64::lazy_condition( lazy_flags & lf, uint8_t condition )
{
    if ( lazySub != lf.kind )
    {
        settle_flags( lf );
        return check_condition( condition );
    }

    uint64_t a = lf.a;
    uint64_t b = lf.b;
    bool r;
    switch ( condition >> 1 )
    {
        case 0: r = ( 0 != ( ( ( a ^ b ) & ( a ^ ( a - b ) ) ) >> 63 ) ); break;  // o
        case 1: r = ( a < b ); break;                                             // b
        case 2: r = ( a == b ); break;                                            // e
        case 3: r = ( a <= b ); break;                                            // be
        case 4: r = ( 0 != ( ( a - b ) >> 63 ) ); break;                          // s
        case 5: r = ( 0 != parity_flag( ( a - b ) >> lf.sh ) ); break;            // p
        case 6: r = ( (int64_t) a < (int64_t) b ); break;                         // l
        default: r = ( (int64_t) a <= (int64_t) b ); break;                       // le
    }
    return ( r != ( 0 != ( condition & 1 ) ) ); // odd conditions are the inverse of even conditions
} //lazy_condition

// Registers by width. 32-bit writes clear the upper half of the register. 8-bit registers are handled by fast_reg8.

template <> always_inlined uint16_t x64::fast_get<uint16_t>( uint32_t r ) { return regs[ r ].w; }
template <> always_inlined uint32_t x64::fast_get<uint32_t>( uint32_t r ) { return regs[ r ].d; }
template <> always_inlined uint64_t x64::fast_get<uint64_t>( uint32_t r ) { return regs[ r ].q; }
always_inlined void x64::fast_set( uint32_t r, uint16_t val ) { regs[ r ].w = val; }
always_inlined void x64::fast_set( uint32_t r, uint32_t val ) { regs[ r ].q = val; }
always_inlined void x64::fast_set( uint32_t r, uint64_t val ) { regs[ r ].q = val; }

always_inlined uint8_t * x64::fast_reg8( uint32_t r, uint32_t rex )
{
    if ( ( 0 == rex ) && ( r >= 4 ) )
        return & regs[ r & 3 ].h; // ah, ch, dh, bh
    return & regs[ r ].b;
} //fast_reg8

static always_inlined uint32_t modrm_reg( uint32_t modrm, uint32_t rex ) { return ( ( modrm >> 3 ) & 7 ) | ( ( rex & 4 ) << 1 ); }
static always_inlined uint32_t modrm_rm( uint32_t modrm, uint32_t rex ) { return ( modrm & 7 ) | ( ( rex & 1 ) << 3 ); }

// Compute the guest address for a modrm that refers to memory, consuming the SIB and displacement. imm_bytes is the size of an
// immediate that follows since rip-relative addresses are relative to the next instruction.

template <bool m32> always_inlined uint64_t x64::fast_ea( uint8_t * & ip, uint32_t modrm, uint32_t rex, int imm_bytes )
{
    uint64_t ea;
    uint32_t rm = modrm & 7;
    if ( 4 != rm )
    {
        if ( modrm >= 0x80 )
            ea = regs[ modrm_rm( modrm, rex ) ].q + (int64_t) (int32_t) fetch<uint32_t>( ip );
        else if ( modrm >= 0x40 )
            ea = regs[ modrm_rm( modrm, rex ) ].q + (int64_t) (int8_t) fetch<uint8_t>( ip );
        else if ( 5 != rm )
            ea = regs[ modrm_rm( modrm, rex ) ].q;
        else
        {
            ea = (uint64_t) (int64_t) (int32_t) fetch<uint32_t>( ip );
            if ( !m32 )
                ea += (uint64_t) ( ip - membase ) + imm_bytes;
        }
    }
    else
    {
        uint32_t sib = fetch<uint8_t>( ip );
        uint32_t index = ( ( sib >> 3 ) & 7 ) | ( ( rex & 2 ) << 2 );
        uint32_t base_reg = ( sib & 7 ) | ( ( rex & 1 ) << 3 );
        if ( modrm >= 0x80 )
            ea = regs[ base_reg ].q + (int64_t) (int32_t) fetch<uint32_t>( ip );
        else if ( modrm >= 0x40 )
            ea = regs[ base_reg ].q + (int64_t) (int8_t) fetch<uint8_t>( ip );
        else if ( 5 != ( sib & 7 ) )
            ea = regs[ base_reg ].q;
        else
            ea = (uint64_t) (int64_t) (int32_t) fetch<uint32_t>( ip );
        if ( 4 != index )
            ea += regs[ index ].q << ( sib >> 6 );
    }

    return m32 ? (uint32_t) ea : ea;
} //fast_ea

// An r/m operand. Decode it once, then read and/or write it.

struct fast_rm
{
    uint8_t * p;    // host address when in memory
    uint32_t r;     // otherwise the register
    bool is_reg;
};

template <bool m32> always_inlined fast_rm x64::fast_decode( uint8_t * & ip, uint32_t modrm, uint32_t rex, int imm_bytes )
{
    fast_rm rm;
    rm.is_reg = ( modrm >= 0xc0 );
    if ( rm.is_reg )
    {
        rm.p = 0;
        rm.r = modrm_rm( modrm, rex );
    }
    else
    {
        rm.p = membase + fast_ea<m32>( ip, modrm, rex, imm_bytes );
        rm.r = 0;
    }
    return rm;
} //fast_decode

template <bool m32> always_inlined uint8_t * x64::fast_decode8( uint8_t * & ip, uint32_t modrm, uint32_t rex, int imm_bytes )
{
    if ( modrm >= 0xc0 )
        return fast_reg8( modrm_rm( modrm, rex ), rex );
    return membase + fast_ea<m32>( ip, modrm, rex, imm_bytes );
} //fast_decode8

template <typename T> always_inlined T x64::fast_read( const fast_rm & rm ) { return rm.is_reg ? fast_get<T>( rm.r ) : ld<T>( rm.p ); }

template <typename T> always_inlined void x64::fast_write( const fast_rm & rm, T val )
{
    if ( rm.is_reg )
        fast_set( rm.r, val );
    else
        st<T>( rm.p, val );
} //fast_write

template <bool m32> always_inlined vec16_t x64::fast_read_xmm( uint8_t * & ip, uint32_t modrm, uint32_t rex, int imm_bytes )
{
    if ( modrm >= 0xc0 )
        return xregs[ modrm_rm( modrm, rex ) ];
    vec16_t v; // guest byte order is also the byte order of vec16_t
    memcpy( (void *) &v, membase + fast_ea<m32>( ip, modrm, rex, imm_bytes ), sizeof( v ) );
    return v;
} //fast_read_xmm

template <bool m32> always_inlined void x64::fast_write_xmm( uint8_t * & ip, uint32_t modrm, uint32_t rex )
{
    const vec16_t & src = xregs[ modrm_reg( modrm, rex ) ];
    if ( modrm >= 0xc0 )
        xregs[ modrm_rm( modrm, rex ) ] = src;
    else
        memcpy( membase + fast_ea<m32>( ip, modrm, rex, 0 ), (const void *) &src, sizeof( src ) );
} //fast_write_xmm

// read the low element of an xmm register or memory

template <bool m32> always_inlined uint64_t x64::fast_read_xmm64( uint8_t * & ip, uint32_t modrm, uint32_t rex )
{
    return ( modrm >= 0xc0 ) ? xregs[ modrm_rm( modrm, rex ) ].get64( 0 ) : ld<uint64_t>( membase + fast_ea<m32>( ip, modrm, rex, 0 ) );
} //fast_read_xmm64

template <bool m32> always_inlined uint32_t x64::fast_read_xmm32( uint8_t * & ip, uint32_t modrm, uint32_t rex )
{
    return ( modrm >= 0xc0 ) ? xregs[ modrm_rm( modrm, rex ) ].get32( 0 ) : ld<uint32_t>( membase + fast_ea<m32>( ip, modrm, rex, 0 ) );
} //fast_read_xmm32

static always_inlined double raw_to_double( uint64_t x ) { double d; memcpy( &d, &x, sizeof( d ) ); return d; }
static always_inlined float raw_to_float( uint32_t x ) { float f; memcpy( &f, &x, sizeof( f ) ); return f; }

template <typename T> always_inlined void x64::fast_ucomi( lazy_flags & lf, T a, T b, bool quiet_nan_is_invalid )
{
    static const uint8_t fcc_flags[ 4 ] = { 0, 1, 0x40, 0x45 }; // G: none, L: C, E: Z, U: ZPC
    uint32_t flags = fcc_flags[ sse_comi( a, b, quiet_nan_is_invalid ) ];     // it checks for NaN first since not all hosts compare them correctly
    rflags = ( rflags & ~(uint64_t) 0x8d5 ) | flags;
    lf.kind = lazyNone;
} //fast_ucomi

template <bool m32> always_inlined void x64::fast_push( uint64_t val )
{
    if ( m32 )
    {
        regs[ rsp ].q -= 4;
        st<uint32_t>( membase + regs[ rsp ].q, (uint32_t) val );
    }
    else
    {
        regs[ rsp ].q -= 8;
        st<uint64_t>( membase + regs[ rsp ].q, val );
    }
} //fast_push

template <bool m32> always_inlined uint64_t x64::fast_pop()
{
    uint8_t * p = membase + regs[ rsp ].q;
    regs[ rsp ].q += ( m32 ? 4 : 8 );
    return m32 ? ld<uint32_t>( p ) : ld<uint64_t>( p );
} //fast_pop

// returns the result of the operation. The result of cmp (7) should be ignored.

template <typename T> always_inlined T x64::fast_math( lazy_flags & lf, uint32_t math, T a, T b )
{
    T r;
    switch ( math )
    {
        case 0: r = (T) ( a + b ); lf.set<T>( lazyAdd, a, b ); break;
        case 1: r = a | b; lf.set<T>( lazySub, r, 0 ); break;
        case 2: { bool c = lazy_carry( lf ); r = op_add<T>( a, b, c ); lf.kind = lazyNone; break; }
        case 3: { bool c = lazy_carry( lf ); r = op_sub<T>( a, b, c ); lf.kind = lazyNone; break; }
        case 4: r = a & b; lf.set<T>( lazySub, r, 0 ); break;
        case 6: r = a ^ b; lf.set<T>( lazySub, r, 0 ); break;
        default: r = (T) ( a - b ); lf.set<T>( lazySub, a, b ); break; // 5 sub, 7 cmp
    }
    return r;
} //fast_math

template <typename T, bool m32> always_inlined void x64::fast_math_rm_r( uint8_t * & ip, uint32_t rex, lazy_flags & lf, uint32_t math )
{
    uint32_t modrm = fetch<uint8_t>( ip );
    fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
    T r = fast_math<T>( lf, math, fast_read<T>( rm ), fast_get<T>( modrm_reg( modrm, rex ) ) );
    if ( 7 != math )
        fast_write<T>( rm, r );
} //fast_math_rm_r

template <typename T, bool m32> always_inlined void x64::fast_math_r_rm( uint8_t * & ip, uint32_t rex, lazy_flags & lf, uint32_t math )
{
    uint32_t modrm = fetch<uint8_t>( ip );
    fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
    uint32_t reg = modrm_reg( modrm, rex );
    T r = fast_math<T>( lf, math, fast_get<T>( reg ), fast_read<T>( rm ) );
    if ( 7 != math )
        fast_set( reg, r );
} //fast_math_r_rm

template <typename T> always_inlined void x64::fast_math_a_imm( uint8_t * & ip, lazy_flags & lf, uint32_t math )
{
    T r = fast_math<T>( lf, math, fast_get<T>( rax ), fetch_imm<T>( ip ) );
    if ( 7 != math )
        fast_set( rax, r );
} //fast_math_a_imm

template <typename T, bool m32, bool imm8> always_inlined void x64::fast_math_rm_imm( uint8_t * & ip, uint32_t rex, lazy_flags & lf ) // 0x81 and 0x83
{
    uint32_t modrm = fetch<uint8_t>( ip );
    fast_rm rm = fast_decode<m32>( ip, modrm, rex, imm8 ? 1 : imm_size<T>::value );
    T imm = imm8 ? (T) (int64_t) (int8_t) fetch<uint8_t>( ip ) : fetch_imm<T>( ip );
    uint32_t math = ( modrm >> 3 ) & 7;
    T r = fast_math<T>( lf, math, fast_read<T>( rm ), imm );
    if ( 7 != math )
        fast_write<T>( rm, r );
} //fast_math_rm_imm

template <typename T, bool m32> always_inlined void x64::fast_test_rm_r( uint8_t * & ip, uint32_t rex, lazy_flags & lf )
{
    uint32_t modrm = fetch<uint8_t>( ip );
    fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
    lf.set<T>( lazySub, fast_read<T>( rm ) & fast_get<T>( modrm_reg( modrm, rex ) ), 0 );
} //fast_test_rm_r

template <typename T, bool m32> always_inlined void x64::fast_mov_rm_r( uint8_t * & ip, uint32_t rex )
{
    uint32_t modrm = fetch<uint8_t>( ip );
    fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
    fast_write<T>( rm, fast_get<T>( modrm_reg( modrm, rex ) ) );
} //fast_mov_rm_r

template <typename T, bool m32> always_inlined void x64::fast_mov_r_rm( uint8_t * & ip, uint32_t rex )
{
    uint32_t modrm = fetch<uint8_t>( ip );
    fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
    fast_set( modrm_reg( modrm, rex ), fast_read<T>( rm ) );
} //fast_mov_r_rm

// shl, shr, and sar of a non-zero count less than the operand width

template <typename T> always_inlined T x64::fast_shift_value( lazy_flags & lf, uint32_t operation, T val, uint32_t shift )
{
    using ST = std::make_signed_t<T>;
    T last, r; // the value prior to shifting the last bit, and the result
    if ( 4 == operation )
    {
        last = (T) ( val << ( shift - 1 ) );
        r = (T) ( last << 1 );
        lf.set<T>( lazyShl, last, r );
    }
    else if ( 5 == operation )
    {
        last = (T) ( val >> ( shift - 1 ) );
        r = (T) ( last >> 1 );
        lf.set<T>( lazyShr, last, r );
    }
    else
    {
        last = (T) ( (ST) val >> ( shift - 1 ) );
        r = (T) ( (ST) last >> 1 );
        lf.set<T>( lazyShr, last, r );
    }
    return r;
} //fast_shift_value

static always_inlined bool is_fast_shift( uint32_t modrm ) { uint32_t operation = ( modrm >> 3 ) & 7; return ( operation >= 4 && operation != 6 ); }

// For 0xc1, 0xd1, and 0xd3: shift by an immediate, 1, and cl. Returns false if run() must execute the instruction.

enum shift_source { shiftImm, shiftOne, shiftCL };

template <typename T, bool m32, int source> always_inlined bool x64::fast_shift_rm( uint8_t * & ip, uint32_t rex, lazy_flags & lf )
{
    uint32_t modrm = fetch<uint8_t>( ip );
    if ( !is_fast_shift( modrm ) )
        return false;
    fast_rm rm = fast_decode<m32>( ip, modrm, rex, ( shiftImm == source ) ? 1 : 0 );
    uint32_t shift = ( shiftImm == source ) ? fetch<uint8_t>( ip ) : ( shiftOne == source ) ? 1 : regs[ rcx ].b;
    shift &= ( 8 == sizeof( T ) ) ? 0x3f : 0x1f;
    if ( ( 2 == sizeof( T ) ) && ( shift >= 16 ) )
        return false;
    T val = fast_read<T>( rm );
    if ( 0 != shift )
        val = fast_shift_value<T>( lf, ( modrm >> 3 ) & 7, val, shift );
    fast_write<T>( rm, val ); // even when shift is 0 since this clears the upper half of 32-bit registers
    return true;
} //fast_shift_rm

// The rest of 0xff and 0xf7 that's common

template <typename T> always_inlined void x64::fast_incdec( lazy_flags & lf, const fast_rm & rm, bool dec )
{
    T val = fast_read<T>( rm );
    bool carry = lazy_carry( lf );
    lf.set_incdec<T>( dec ? lazyDec : lazyInc, val, carry );
    fast_write<T>( rm, (T) ( dec ? ( val - 1 ) : ( val + 1 ) ) );
} //fast_incdec

template <typename T, bool m32> always_inlined bool x64::fast_f7( uint8_t * & ip, uint32_t rex, lazy_flags & lf )
{
    uint32_t modrm = fetch<uint8_t>( ip );
    uint32_t operation = ( modrm >> 3 ) & 7;
    if ( 0 == operation ) // test r/m, imm
    {
        fast_rm rm = fast_decode<m32>( ip, modrm, rex, imm_size<T>::value );
        T imm = fetch_imm<T>( ip );
        lf.set<T>( lazySub, fast_read<T>( rm ) & imm, 0 );
        return true;
    }
    if ( 2 == operation ) // not
    {
        fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
        fast_write<T>( rm, (T) ~fast_read<T>( rm ) );
        return true;
    }
    if ( 3 == operation ) // neg
    {
        fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
        T val = fast_read<T>( rm );
        lf.set<T>( lazySub, 0, val );
        fast_write<T>( rm, (T) ( 0 - val ) );
        return true;
    }
    return false;
} //fast_f7

// Signed multiply updates just C and O. The other flags are undefined and left alone, as in run()

always_inlined uint32_t x64::fast_imul( lazy_flags & lf, uint32_t a, uint32_t b )
{
    int64_t result = (int64_t) (int32_t) a * (int64_t) (int32_t) b;
    settle_flags( lf );
    setflag_CO( result != (int64_t) (int32_t) result );
    return (uint32_t) result;
} //fast_imul

always_inlined uint64_t x64::fast_imul( lazy_flags & lf, uint64_t a, uint64_t b )
{
    int64_t high = 0;
    uint64_t low = CMultiply128::mul_s64_s64( (int64_t) a, (int64_t) b, &high );
    settle_flags( lf );
    setflag_CO( high != ( ( (int64_t) low < 0 ) ? -1 : 0 ) );
    return low;
} //fast_imul

template <bool m32> not_inlined uint64_t x64::run_fast()
{
    // Operand-size and repeat prefixes select among instructions after 0x0f
    const uint32_t pfx66 = 0x100;
    const uint32_t pfxf3 = 0x200;
    const uint32_t pfxf2 = 0x300;
    const uint32_t W = 0x100; // REX.W is folded into the opcode as this bit

    uint8_t * const mbase = membase;
    uint8_t * ip = mbase + rip;
    uint8_t * start;            // of the current instruction
    uint64_t count = 0;         // instructions started here, including the one that's left for run()
    uint32_t op, rex, modrm, pfx;
    lazy_flags lf = { lazyNone, 0, 0, 0 };

    for ( ;; )
    {
        start = ip;
        count++;
        op = *ip++;
        rex = 0;
        if ( !m32 && ( 0x40 == ( op & 0xf0 ) ) )
        {
            rex = op;
            op = *ip++ | ( ( rex & 8 ) << 5 );
        }

        switch ( op )
        {
            #define FAST_MATH_CASES( opcode, math ) \
                case opcode: /* r/m8, r8 */ \
                { \
                    modrm = *ip++; \
                    uint8_t * p = fast_decode8<m32>( ip, modrm, rex, 0 ); \
                    uint8_t r = fast_math<uint8_t>( lf, math, *p, *fast_reg8( modrm_reg( modrm, rex ), rex ) ); \
                    if ( 7 != math ) \
                        *p = r; \
                    break; \
                } \
                case opcode + 1: { fast_math_rm_r<uint32_t, m32>( ip, rex, lf, math ); break; } \
                case ( opcode + 1 ) | W: { fast_math_rm_r<uint64_t, m32>( ip, rex, lf, math ); break; } \
                case opcode + 2: /* r8, r/m8 */ \
                { \
                    modrm = *ip++; \
                    uint8_t src = *fast_decode8<m32>( ip, modrm, rex, 0 ); \
                    uint8_t * p = fast_reg8( modrm_reg( modrm, rex ), rex ); \
                    uint8_t r = fast_math<uint8_t>( lf, math, *p, src ); \
                    if ( 7 != math ) \
                        *p = r; \
                    break; \
                } \
                case opcode + 3: { fast_math_r_rm<uint32_t, m32>( ip, rex, lf, math ); break; } \
                case ( opcode + 3 ) | W: { fast_math_r_rm<uint64_t, m32>( ip, rex, lf, math ); break; } \
                case opcode + 4: /* al, imm8 */ \
                { \
                    uint8_t r = fast_math<uint8_t>( lf, math, regs[ rax ].b, *ip++ ); \
                    if ( 7 != math ) \
                        regs[ rax ].b = r; \
                    break; \
                } \
                case opcode + 5: { fast_math_a_imm<uint32_t>( ip, lf, math ); break; } \
                case ( opcode + 5 ) | W: { fast_math_a_imm<uint64_t>( ip, lf, math ); break; }

            FAST_MATH_CASES( 0x00, 0 )
            FAST_MATH_CASES( 0x08, 1 )
            FAST_MATH_CASES( 0x10, 2 )
            FAST_MATH_CASES( 0x18, 3 )
            FAST_MATH_CASES( 0x20, 4 )
            FAST_MATH_CASES( 0x28, 5 )
            FAST_MATH_CASES( 0x30, 6 )
            FAST_MATH_CASES( 0x38, 7 )

            case 0x26: case 0x2e: case 0x36: case 0x3e: { count--; break; } // ignored segment prefixes, branch hints, and notrack. part of the next instruction

            case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: // inc. just 32-bit mode gets here
            case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f: // dec
            {
                if ( !m32 )
                    goto leave; // more than one REX prefix
                fast_rm rm = { 0, op & 7, true };
                fast_incdec<uint32_t>( lf, rm, ( op >= 0x48 ) );
                break;
            }

            case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: // push
            {
                fast_push<m32>( regs[ modrm_rm( op, rex ) ].q );
                break;
            }
            case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: // pop
            {
                uint64_t val = fast_pop<m32>();
                regs[ modrm_rm( op, rex ) ].q = val;
                break;
            }
            case 0x63 | W: // movsxd
            {
                modrm = *ip++;
                fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
                regs[ modrm_reg( modrm, rex ) ].q = (uint64_t) (int64_t) (int32_t) fast_read<uint32_t>( rm );
                break;
            }
            case 0x68: { uint32_t imm = fetch<uint32_t>( ip ); fast_push<m32>( (uint64_t) (int64_t) (int32_t) imm ); break; }
            case 0x6a: { uint8_t imm = *ip++; fast_push<m32>( (uint64_t) (int64_t) (int8_t) imm ); break; }

            #define FAST_IMUL_IMM( opcode, T, imm_bytes, imm ) \
                case opcode: \
                { \
                    modrm = *ip++; \
                    fast_rm rm = fast_decode<m32>( ip, modrm, rex, imm_bytes ); \
                    T val = (T) (int64_t) imm; \
                    fast_set( modrm_reg( modrm, rex ), fast_imul( lf, fast_read<T>( rm ), val ) ); \
                    break; \
                }

            FAST_IMUL_IMM( 0x69, uint32_t, 4, (int32_t) fetch<uint32_t>( ip ) )
            FAST_IMUL_IMM( 0x69 | W, uint64_t, 4, (int32_t) fetch<uint32_t>( ip ) )
            FAST_IMUL_IMM( 0x6b, uint32_t, 1, (int8_t) *ip++ )
            FAST_IMUL_IMM( 0x6b | W, uint64_t, 1, (int8_t) *ip++ )

            // Use a case for each condition so each is evaluated without another switch at runtime

            #define FAST_JCC8( cc ) \
                case 0x70 + cc: { int64_t offset = (int8_t) *ip++; if ( lazy_condition( lf, cc ) ) ip += offset; break; }

            FAST_JCC8( 0 )  FAST_JCC8( 1 )  FAST_JCC8( 2 )  FAST_JCC8( 3 )  FAST_JCC8( 4 )  FAST_JCC8( 5 )  FAST_JCC8( 6 )  FAST_JCC8( 7 )
            FAST_JCC8( 8 )  FAST_JCC8( 9 )  FAST_JCC8( 10 ) FAST_JCC8( 11 ) FAST_JCC8( 12 ) FAST_JCC8( 13 ) FAST_JCC8( 14 ) FAST_JCC8( 15 )

            case 0x80: // math r/m8, imm8
            {
                modrm = *ip++;
                uint8_t * p = fast_decode8<m32>( ip, modrm, rex, 1 );
                uint32_t math = ( modrm >> 3 ) & 7;
                uint8_t r = fast_math<uint8_t>( lf, math, *p, *ip++ );
                if ( 7 != math )
                    *p = r;
                break;
            }
            case 0x81: { fast_math_rm_imm<uint32_t, m32, false>( ip, rex, lf ); break; }
            case 0x81 | W: { fast_math_rm_imm<uint64_t, m32, false>( ip, rex, lf ); break; }
            case 0x83: { fast_math_rm_imm<uint32_t, m32, true>( ip, rex, lf ); break; }
            case 0x83 | W: { fast_math_rm_imm<uint64_t, m32, true>( ip, rex, lf ); break; }
            case 0x84: // test r/m8, r8
            {
                modrm = *ip++;
                uint8_t val = *fast_decode8<m32>( ip, modrm, rex, 0 );
                lf.set<uint8_t>( lazySub, val & *fast_reg8( modrm_reg( modrm, rex ), rex ), 0 );
                break;
            }
            case 0x85: { fast_test_rm_r<uint32_t, m32>( ip, rex, lf ); break; }
            case 0x85 | W: { fast_test_rm_r<uint64_t, m32>( ip, rex, lf ); break; }
            case 0x88: // mov r/m8, r8
            {
                modrm = *ip++;
                uint8_t * p = fast_decode8<m32>( ip, modrm, rex, 0 );
                *p = *fast_reg8( modrm_reg( modrm, rex ), rex );
                break;
            }
            case 0x89: { fast_mov_rm_r<uint32_t, m32>( ip, rex ); break; }
            case 0x89 | W: { fast_mov_rm_r<uint64_t, m32>( ip, rex ); break; }
            case 0x8a: // mov r8, r/m8
            {
                modrm = *ip++;
                uint8_t val = *fast_decode8<m32>( ip, modrm, rex, 0 );
                *fast_reg8( modrm_reg( modrm, rex ), rex ) = val;
                break;
            }
            case 0x8b: { fast_mov_r_rm<uint32_t, m32>( ip, rex ); break; }
            case 0x8b | W: { fast_mov_r_rm<uint64_t, m32>( ip, rex ); break; }
            case 0x8d: // lea
            case 0x8d | W:
            {
                modrm = *ip++;
                if ( modrm >= 0xc0 )
                    goto leave;
                uint64_t ea = fast_ea<m32>( ip, modrm, rex, 0 );
                regs[ modrm_reg( modrm, rex ) ].q = ( op & W ) ? ea : (uint32_t) ea;
                break;
            }
            case 0x90: { if ( 0 != rex ) goto leave; break; } // nop. with rex it's xchg
            case 0x98: { regs[ rax ].q = (uint32_t) (int32_t) (int16_t) regs[ rax ].w; break; } // cwde
            case 0x98 | W: { regs[ rax ].q = (uint64_t) (int64_t) (int32_t) regs[ rax ].d; break; } // cdqe
            case 0x99: { regs[ rdx ].q = (uint32_t) ( (int32_t) regs[ rax ].d >> 31 ); break; } // cdq
            case 0x99 | W: { regs[ rdx ].q = (uint64_t) ( (int64_t) regs[ rax ].q >> 63 ); break; } // cqo

            // mov between al/eax and an absolute address. In 64-bit mode the address is 8 bytes and the instructions are rare

            case 0xa0: { if ( !m32 ) goto leave; regs[ rax ].b = mbase[ fetch<uint32_t>( ip ) ]; break; }
            case 0xa1: { if ( !m32 ) goto leave; regs[ rax ].q = ld<uint32_t>( mbase + fetch<uint32_t>( ip ) ); break; }
            case 0xa2: { if ( !m32 ) goto leave; mbase[ fetch<uint32_t>( ip ) ] = regs[ rax ].b; break; }
            case 0xa3: { if ( !m32 ) goto leave; st<uint32_t>( mbase + fetch<uint32_t>( ip ), regs[ rax ].d ); break; }

            case 0xa8: { uint8_t imm = *ip++; lf.set<uint8_t>( lazySub, regs[ rax ].b & imm, 0 ); break; } // test al, imm8
            case 0xa9: { uint32_t imm = fetch<uint32_t>( ip ); lf.set<uint32_t>( lazySub, regs[ rax ].d & imm, 0 ); break; }
            case 0xa9 | W: { uint64_t imm = fetch_imm<uint64_t>( ip ); lf.set<uint64_t>( lazySub, regs[ rax ].q & imm, 0 ); break; }

            case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7: // mov r8, imm8
            {
                uint8_t imm = *ip++;
                *fast_reg8( modrm_rm( op, rex ), rex ) = imm;
                break;
            }
            case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf: // mov r32, imm32
            {
                regs[ modrm_rm( op, rex ) ].q = fetch<uint32_t>( ip );
                break;
            }
            case 0xb8 | W: case 0xb9 | W: case 0xba | W: case 0xbb | W: case 0xbc | W: case 0xbd | W: case 0xbe | W: case 0xbf | W: // mov r64, imm64
            {
                regs[ modrm_rm( op, rex ) ].q = fetch<uint64_t>( ip );
                break;
            }
            case 0xc0: case 0xd0: // shift r/m8, imm8 and 1
            {
                modrm = *ip++;
                if ( !is_fast_shift( modrm ) )
                    goto leave;
                uint8_t * p = fast_decode8<m32>( ip, modrm, rex, ( 0xc0 == op ) ? 1 : 0 );
                uint32_t shift = ( 0xc0 == op ) ? ( *ip++ & 0x1f ) : 1;
                if ( shift >= 8 )
                    goto leave;
                if ( 0 != shift )
                    *p = fast_shift_value<uint8_t>( lf, ( modrm >> 3 ) & 7, *p, shift );
                break;
            }
            case 0xc1: { if ( !fast_shift_rm<uint32_t, m32, shiftImm>( ip, rex, lf ) ) goto leave; break; }
            case 0xc1 | W: { if ( !fast_shift_rm<uint64_t, m32, shiftImm>( ip, rex, lf ) ) goto leave; break; }
            case 0xd1: { if ( !fast_shift_rm<uint32_t, m32, shiftOne>( ip, rex, lf ) ) goto leave; break; }
            case 0xd1 | W: { if ( !fast_shift_rm<uint64_t, m32, shiftOne>( ip, rex, lf ) ) goto leave; break; }
            case 0xd3: { if ( !fast_shift_rm<uint32_t, m32, shiftCL>( ip, rex, lf ) ) goto leave; break; }
            case 0xd3 | W: { if ( !fast_shift_rm<uint64_t, m32, shiftCL>( ip, rex, lf ) ) goto leave; break; }

            case 0xc2: { uint16_t imm = fetch<uint16_t>( ip ); ip = mbase + fast_pop<m32>(); regs[ rsp ].q += imm; break; } // ret imm16
            case 0xc3: { ip = mbase + fast_pop<m32>(); break; } // ret
            case 0xc6: // mov r/m8, imm8
            {
                modrm = *ip++;
                if ( 0 != ( modrm & 0x38 ) )
                    goto leave;
                uint8_t * p = fast_decode8<m32>( ip, modrm, rex, 1 );
                *p = *ip++;
                break;
            }
            case 0xc7: // mov r/m32, imm32
            {
                modrm = *ip++;
                fast_rm rm = fast_decode<m32>( ip, modrm, rex, 4 );
                fast_write<uint32_t>( rm, fetch<uint32_t>( ip ) );
                break;
            }
            case 0xc7 | W: // mov r/m64, sign-extended imm32
            {
                modrm = *ip++;
                fast_rm rm = fast_decode<m32>( ip, modrm, rex, 4 );
                fast_write<uint64_t>( rm, fetch_imm<uint64_t>( ip ) );
                break;
            }
            case 0xc9: // leave
            {
                regs[ rsp ].q = regs[ rbp ].q;
                uint64_t val = fast_pop<m32>();
                regs[ rbp ].q = val;
                break;
            }
            case 0xe8: // call
            {
                int64_t offset = (int32_t) fetch<uint32_t>( ip );
                fast_push<m32>( (uint64_t) ( ip - mbase ) );
                ip += offset;
                break;
            }
            case 0xe9: { int64_t offset = (int32_t) fetch<uint32_t>( ip ); ip += offset; break; } // jmp
            case 0xeb: { int64_t offset = (int8_t) *ip++; ip += offset; break; } // jmp

            case 0xf6:
            {
                modrm = *ip++;
                if ( 0 != ( modrm & 0x38 ) )
                    goto leave;
                uint8_t val = *fast_decode8<m32>( ip, modrm, rex, 1 ); // test r/m8, imm8
                uint8_t imm = *ip++;
                lf.set<uint8_t>( lazySub, val & imm, 0 );
                break;
            }
            case 0xf7: { if ( !fast_f7<uint32_t, m32>( ip, rex, lf ) ) goto leave; break; }
            case 0xf7 | W: { if ( !fast_f7<uint64_t, m32>( ip, rex, lf ) ) goto leave; break; }
            case 0xfe: // inc and dec r/m8
            {
                modrm = *ip++;
                if ( modrm & 0x30 )
                    goto leave;
                uint8_t * p = fast_decode8<m32>( ip, modrm, rex, 0 );
                uint8_t val = *p;
                bool dec = ( 0 != ( modrm & 8 ) );
                bool carry = lazy_carry( lf );
                lf.set_incdec<uint8_t>( dec ? lazyDec : lazyInc, val, carry );
                *p = (uint8_t) ( dec ? ( val - 1 ) : ( val + 1 ) );
                break;
            }
            case 0xff:
            case 0xff | W:
            {
                modrm = *ip++;
                uint32_t operation = ( modrm >> 3 ) & 7;
                if ( operation <= 1 ) // inc and dec
                {
                    fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
                    if ( op & W )
                        fast_incdec<uint64_t>( lf, rm, ( 1 == operation ) );
                    else
                        fast_incdec<uint32_t>( lf, rm, ( 1 == operation ) );
                    break;
                }

                if ( 2 != operation && 4 != operation && 6 != operation )
                    goto leave;

                fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
                uint64_t val = m32 ? fast_read<uint32_t>( rm ) : fast_read<uint64_t>( rm );
                if ( 6 == operation ) // push
                    fast_push<m32>( val );
                else
                {
                    if ( 2 == operation ) // call. otherwise jmp
                        fast_push<m32>( (uint64_t) ( ip - mbase ) );
                    ip = mbase + val;
                }
                break;
            }

            case 0x0f:
            case 0x0f | W:
            {
                op = *ip++ | ( op & W );
                switch ( op )
                {
                    case 0x10: case 0x28: // movups, movaps xmm, xmm/m128
                    {
                        modrm = *ip++;
                        vec16_t src = fast_read_xmm<m32>( ip, modrm, rex, 0 );
                        xregs[ modrm_reg( modrm, rex ) ] = src;
                        break;
                    }
                    case 0x11: case 0x29: { modrm = *ip++; fast_write_xmm<m32>( ip, modrm, rex ); break; } // movups, movaps xmm/m128, xmm
                    case 0x1f: // nop
                    {
                        modrm = *ip++;
                        if ( ( modrm >= 0xc0 ) || ( 0 != ( modrm & 0x38 ) ) )
                            goto leave;
                        fast_ea<m32>( ip, modrm, rex, 0 );
                        break;
                    }

                    #define FAST_CMOV_CASES( cc ) case 0x40 + cc: case ( 0x40 + cc ) | W:

                    FAST_CMOV_CASES( 0 )  FAST_CMOV_CASES( 1 )  FAST_CMOV_CASES( 2 )  FAST_CMOV_CASES( 3 )
                    FAST_CMOV_CASES( 4 )  FAST_CMOV_CASES( 5 )  FAST_CMOV_CASES( 6 )  FAST_CMOV_CASES( 7 )
                    FAST_CMOV_CASES( 8 )  FAST_CMOV_CASES( 9 )  FAST_CMOV_CASES( 10 ) FAST_CMOV_CASES( 11 )
                    FAST_CMOV_CASES( 12 ) FAST_CMOV_CASES( 13 ) FAST_CMOV_CASES( 14 ) FAST_CMOV_CASES( 15 )
                    {
                        modrm = *ip++;
                        fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
                        uint32_t reg = modrm_reg( modrm, rex );
                        bool move = lazy_condition( lf, op & 0xf );
                        if ( op & W )
                        {
                            if ( move )
                                regs[ reg ].q = fast_read<uint64_t>( rm );
                        }
                        else
                            regs[ reg ].q = move ? fast_read<uint32_t>( rm ) : regs[ reg ].d; // zero-extends even when not moved
                        break;
                    }

                    case 0x57: // xorps
                    {
                        modrm = *ip++;
                        vec16_t src = fast_read_xmm<m32>( ip, modrm, rex, 0 );
                        vec16_t & dst = xregs[ modrm_reg( modrm, rex ) ];
                        dst.set64( 0, dst.get64( 0 ) ^ src.get64( 0 ) );
                        dst.set64( 1, dst.get64( 1 ) ^ src.get64( 1 ) );
                        break;
                    }
                    case 0x2e: case 0x2f: // ucomiss, comiss
                    {
                        modrm = *ip++;
                        float b = raw_to_float( fast_read_xmm32<m32>( ip, modrm, rex ) );
                        fast_ucomi<float>( lf, xregs[ modrm_reg( modrm, rex ) ].getf( 0 ), b, 0x2f == op );
                        break;
                    }

                    #define FAST_JCC32( cc ) \
                        case 0x80 + cc: { int64_t offset = (int32_t) fetch<uint32_t>( ip ); if ( lazy_condition( lf, cc ) ) ip += offset; break; }

                    FAST_JCC32( 0 )  FAST_JCC32( 1 )  FAST_JCC32( 2 )  FAST_JCC32( 3 )  FAST_JCC32( 4 )  FAST_JCC32( 5 )
                    FAST_JCC32( 6 )  FAST_JCC32( 7 )  FAST_JCC32( 8 )  FAST_JCC32( 9 )  FAST_JCC32( 10 ) FAST_JCC32( 11 )
                    FAST_JCC32( 12 ) FAST_JCC32( 13 ) FAST_JCC32( 14 ) FAST_JCC32( 15 )

                    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: // setcc
                    case 0x98: case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
                    {
                        modrm = *ip++;
                        uint8_t * p = fast_decode8<m32>( ip, modrm, rex, 0 );
                        *p = lazy_condition( lf, op & 0xf );
                        break;
                    }

                    #define FAST_IMUL( opcode, T ) \
                        case opcode: \
                        { \
                            modrm = *ip++; \
                            fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 ); \
                            uint32_t reg = modrm_reg( modrm, rex ); \
                            fast_set( reg, fast_imul( lf, fast_get<T>( reg ), fast_read<T>( rm ) ) ); \
                            break; \
                        }

                    #define FAST_BT( opcode, T ) \
                        case opcode: \
                        { \
                            modrm = *ip++; \
                            if ( modrm < 0xc0 ) \
                                goto leave; /* the bit may be outside of the operand */ \
                            uint32_t bit = regs[ modrm_reg( modrm, rex ) ].b & ( 8 * sizeof( T ) - 1 ); \
                            settle_flags( lf ); \
                            setflag_c( 0 != ( ( fast_get<T>( modrm_rm( modrm, rex ) ) >> bit ) & 1 ) ); \
                            break; \
                        }

                    FAST_BT( 0xa3, uint32_t )
                    FAST_BT( 0xa3 | W, uint64_t )
                    FAST_IMUL( 0xaf, uint32_t )
                    FAST_IMUL( 0xaf | W, uint64_t )

                    case 0xb6: case 0xb6 | W: // movzx r, r/m8
                    {
                        modrm = *ip++;
                        uint8_t val = *fast_decode8<m32>( ip, modrm, rex, 0 );
                        regs[ modrm_reg( modrm, rex ) ].q = val;
                        break;
                    }
                    case 0xb7: case 0xb7 | W: // movzx r, r/m16
                    {
                        modrm = *ip++;
                        fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
                        regs[ modrm_reg( modrm, rex ) ].q = fast_read<uint16_t>( rm );
                        break;
                    }
                    case 0xbe: case 0xbe | W: // movsx r, r/m8
                    {
                        modrm = *ip++;
                        int64_t val = (int8_t) *fast_decode8<m32>( ip, modrm, rex, 0 );
                        regs[ modrm_reg( modrm, rex ) ].q = ( op & W ) ? (uint64_t) val : (uint32_t) val;
                        break;
                    }
                    case 0xbf: case 0xbf | W: // movsx r, r/m16
                    {
                        modrm = *ip++;
                        fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
                        int64_t val = (int16_t) fast_read<uint16_t>( rm );
                        regs[ modrm_reg( modrm, rex ) ].q = ( op & W ) ? (uint64_t) val : (uint32_t) val;
                        break;
                    }
                    case 0xc8: case 0xc9: case 0xca: case 0xcb: case 0xcc: case 0xcd: case 0xce: case 0xcf: // bswap r32
                    {
                        uint32_t r = modrm_rm( op, rex );
                        regs[ r ].q = flip_endian32( regs[ r ].d );
                        break;
                    }
                    case 0xc8 | W: case 0xc9 | W: case 0xca | W: case 0xcb | W: case 0xcc | W: case 0xcd | W: case 0xce | W: case 0xcf | W: // bswap r64
                    {
                        uint32_t r = modrm_rm( op, rex );
                        regs[ r ].q = flip_endian64( regs[ r ].q );
                        break;
                    }
                    default: goto leave;
                }
                break;
            }

            case 0x66: // 16-bit operands and packed integer/double SSE2
            {
                op = *ip++;
                if ( 0x2e == op ) // compilers generate nops with this
                {
                    rex = 0;
                    op = *ip++;
                }
                if ( 0 == rex && !m32 && ( 0x40 == ( op & 0xf0 ) ) )
                {
                    rex = op;
                    op = *ip++;
                }

                if ( 0x0f == op )
                {
                    pfx = pfx66;
                    goto prefixed_0f;
                }

                if ( rex & 8 )
                    goto leave;

                switch ( op )
                {
                    #define FAST_MATH16_CASES( opcode, math ) \
                        case opcode + 1: { fast_math_rm_r<uint16_t, m32>( ip, rex, lf, math ); break; } \
                        case opcode + 3: { fast_math_r_rm<uint16_t, m32>( ip, rex, lf, math ); break; } \
                        case opcode + 5: { fast_math_a_imm<uint16_t>( ip, lf, math ); break; }

                    FAST_MATH16_CASES( 0x00, 0 )
                    FAST_MATH16_CASES( 0x08, 1 )
                    FAST_MATH16_CASES( 0x20, 4 )
                    FAST_MATH16_CASES( 0x28, 5 )
                    FAST_MATH16_CASES( 0x30, 6 )
                    FAST_MATH16_CASES( 0x38, 7 )

                    case 0x81: { fast_math_rm_imm<uint16_t, m32, false>( ip, rex, lf ); break; }
                    case 0x83: { fast_math_rm_imm<uint16_t, m32, true>( ip, rex, lf ); break; }
                    case 0x85: { fast_test_rm_r<uint16_t, m32>( ip, rex, lf ); break; }
                    case 0x89: { fast_mov_rm_r<uint16_t, m32>( ip, rex ); break; }
                    case 0x8b: { fast_mov_r_rm<uint16_t, m32>( ip, rex ); break; }
                    case 0x90: { if ( 0 != rex ) goto leave; break; }
                    case 0xc1:
                    {
                        modrm = *ip;
                        if ( ( modrm >= 0xc0 ) && ( 0 == ( modrm & 0x30 ) ) && ( 8 == ip[ 1 ] ) ) // rol and ror by 8 swap bytes
                        {
                            ip += 2;
                            uint32_t r = modrm_rm( modrm, rex );
                            uint16_t val = flip_endian16( regs[ r ].w );
                            regs[ r ].w = val;
                            settle_flags( lf );
                            setflag_c( 0 != ( ( modrm & 8 ) ? ( val >> 15 ) : ( val & 1 ) ) );
                            break;
                        }
                        if ( !fast_shift_rm<uint16_t, m32, shiftImm>( ip, rex, lf ) )
                            goto leave;
                        break;
                    }
                    case 0xd1: { if ( !fast_shift_rm<uint16_t, m32, shiftOne>( ip, rex, lf ) ) goto leave; break; }
                    case 0xc7:
                    {
                        modrm = *ip++;
                        fast_rm rm = fast_decode<m32>( ip, modrm, rex, 2 );
                        fast_write<uint16_t>( rm, fetch<uint16_t>( ip ) );
                        break;
                    }
                    case 0xf7: { if ( !fast_f7<uint16_t, m32>( ip, rex, lf ) ) goto leave; break; }
                    default: goto leave;
                }
                break;
            }

            case 0xf2:
            case 0xf3:
            {
                pfx = ( 0xf3 == op ) ? pfxf3 : pfxf2;
                op = *ip++;
                if ( 0 == rex && !m32 && ( 0x40 == ( op & 0xf0 ) ) )
                {
                    rex = op;
                    op = *ip++;
                }
                if ( 0x0f != op )
                    goto leave;

prefixed_0f:
                op = *ip++;
                modrm = *ip++; // everything handled here has one. endbr is checked specially
                uint32_t reg = modrm_reg( modrm, rex );

                switch ( op | pfx )
                {
                    case 0x10 | pfx66: case 0x28 | pfx66: case 0x6f | pfx66: case 0x6f | pfxf3: // movupd, movapd, movdqa, movdqu
                    {
                        vec16_t src = fast_read_xmm<m32>( ip, modrm, rex, 0 );
                        xregs[ reg ] = src;
                        break;
                    }
                    case 0x11 | pfx66: case 0x29 | pfx66: case 0x7f | pfx66: case 0x7f | pfxf3: { fast_write_xmm<m32>( ip, modrm, rex ); break; }
                    case 0xe7 | pfx66: // movntdq
                    {
                        if ( modrm >= 0xc0 )
                            goto leave;
                        fast_write_xmm<m32>( ip, modrm, rex );
                        break;
                    }
                    case 0x10 | pfxf2: // movsd xmm, xmm/m64
                    {
                        uint64_t val = fast_read_xmm64<m32>( ip, modrm, rex );
                        xregs[ reg ].set64( 0, val );
                        if ( modrm < 0xc0 )
                            xregs[ reg ].set64( 1, 0 );
                        break;
                    }
                    case 0x10 | pfxf3: // movss xmm, xmm/m32
                    {
                        uint32_t val = fast_read_xmm32<m32>( ip, modrm, rex );
                        xregs[ reg ].set32( 0, val );
                        if ( modrm < 0xc0 )
                        {
                            xregs[ reg ].set32( 1, 0 );
                            xregs[ reg ].set64( 1, 0 );
                        }
                        break;
                    }
                    case 0x11 | pfxf2: // movsd xmm/m64, xmm
                    {
                        uint64_t val = xregs[ reg ].get64( 0 );
                        if ( modrm >= 0xc0 )
                            xregs[ modrm_rm( modrm, rex ) ].set64( 0, val );
                        else
                            st<uint64_t>( mbase + fast_ea<m32>( ip, modrm, rex, 0 ), val );
                        break;
                    }
                    case 0x11 | pfxf3: // movss xmm/m32, xmm
                    {
                        uint32_t val = xregs[ reg ].get32( 0 );
                        if ( modrm >= 0xc0 )
                            xregs[ modrm_rm( modrm, rex ) ].set32( 0, val );
                        else
                            st<uint32_t>( mbase + fast_ea<m32>( ip, modrm, rex, 0 ), val );
                        break;
                    }
                    case 0x1e | pfxf3: // endbr64 and endbr32
                    {
                        if ( 0xfa != modrm && 0xfb != modrm )
                            goto leave;
                        break;
                    }
                    case 0xbe | pfx66: // movsx r16, r/m8
                    {
                        if ( rex & 8 )
                            goto leave;
                        int8_t val = (int8_t) *fast_decode8<m32>( ip, modrm, rex, 0 );
                        regs[ reg ].w = (uint16_t) (int16_t) val;
                        break;
                    }
                    case 0x1f | pfx66: // nop
                    {
                        if ( ( modrm >= 0xc0 ) || ( 0 != ( modrm & 0x38 ) ) )
                            goto leave;
                        fast_ea<m32>( ip, modrm, rex, 0 );
                        break;
                    }
                    case 0x2a | pfxf2: // cvtsi2sd
                    case 0x2a | pfxf3: // cvtsi2ss
                    {
                        fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
                        int64_t val = ( rex & 8 ) ? (int64_t) fast_read<uint64_t>( rm ) : (int64_t) (int32_t) fast_read<uint32_t>( rm );
                        if ( pfxf2 == pfx )
                            xregs[ reg ].setd( 0, sse_from_int<double>( val ) );
                        else
                            xregs[ reg ].setf( 0, sse_from_int<float>( val ) );
                        break;
                    }
                    case 0x2e | pfx66: case 0x2f | pfx66: // ucomisd, comisd
                    {
                        double b = raw_to_double( fast_read_xmm64<m32>( ip, modrm, rex ) );
                        fast_ucomi<double>( lf, xregs[ reg ].getd( 0 ), b, 0x2f == op );
                        break;
                    }

                    #define FAST_SCALAR_MATH( opcode, func ) \
                        case opcode | pfxf2: \
                        { \
                            double b = raw_to_double( fast_read_xmm64<m32>( ip, modrm, rex ) ); \
                            xregs[ reg ].setd( 0, func( xregs[ reg ].getd( 0 ), b ) ); \
                            break; \
                        } \
                        case opcode | pfxf3: \
                        { \
                            float b = raw_to_float( fast_read_xmm32<m32>( ip, modrm, rex ) ); \
                            xregs[ reg ].setf( 0, func( xregs[ reg ].getf( 0 ), b ) ); \
                            break; \
                        }

                    FAST_SCALAR_MATH( 0x58, sse_fadd )
                    FAST_SCALAR_MATH( 0x59, sse_fmul )
                    FAST_SCALAR_MATH( 0x5c, sse_fsub )
                    FAST_SCALAR_MATH( 0x5e, sse_fdiv )

                    #define FAST_XMM_OP( opcode, e0, e1 ) \
                        case opcode | pfx66: \
                        { \
                            vec16_t src = fast_read_xmm<m32>( ip, modrm, rex, 0 ); \
                            vec16_t & dst = xregs[ reg ]; \
                            uint64_t d0 = dst.get64( 0 ), d1 = dst.get64( 1 ), s0 = src.get64( 0 ), s1 = src.get64( 1 ); \
                            (void) d0; (void) d1; (void) s0; (void) s1; \
                            dst.set64( 0, e0 ); \
                            dst.set64( 1, e1 ); \
                            break; \
                        }

                    FAST_XMM_OP( 0x54, d0 & s0, d1 & s1 ) // andpd
                    FAST_XMM_OP( 0x57, d0 ^ s0, d1 ^ s1 ) // xorpd
                    FAST_XMM_OP( 0x6c, d0, s0 )           // punpcklqdq
                    FAST_XMM_OP( 0xdb, d0 & s0, d1 & s1 ) // pand
                    FAST_XMM_OP( 0xeb, d0 | s0, d1 | s1 ) // por
                    FAST_XMM_OP( 0xef, d0 ^ s0, d1 ^ s1 ) // pxor

                    case 0x6e | pfx66: // movd, movq xmm, r/m
                    {
                        fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
                        uint64_t val = ( rex & 8 ) ? fast_read<uint64_t>( rm ) : fast_read<uint32_t>( rm );
                        xregs[ reg ].set64( 0, val );
                        xregs[ reg ].set64( 1, 0 );
                        break;
                    }
                    case 0x7e | pfx66: // movd, movq r/m, xmm
                    {
                        fast_rm rm = fast_decode<m32>( ip, modrm, rex, 0 );
                        if ( rex & 8 )
                            fast_write<uint64_t>( rm, xregs[ reg ].get64( 0 ) );
                        else
                            fast_write<uint32_t>( rm, xregs[ reg ].get32( 0 ) );
                        break;
                    }
                    case 0x7e | pfxf3: // movq xmm, xmm/m64
                    {
                        uint64_t val = fast_read_xmm64<m32>( ip, modrm, rex );
                        xregs[ reg ].set64( 0, val );
                        xregs[ reg ].set64( 1, 0 );
                        break;
                    }
                    case 0xd6 | pfx66: // movq m64, xmm
                    {
                        if ( modrm >= 0xc0 )
                            goto leave;
                        st<uint64_t>( mbase + fast_ea<m32>( ip, modrm, rex, 0 ), xregs[ reg ].get64( 0 ) );
                        break;
                    }

                    // The strlen/strchr/memcmp family

                    case 0x74 | pfx66: // pcmpeqb
                    {
                        vec16_t src = fast_read_xmm<m32>( ip, modrm, rex, 0 );
                        vec16_t dst = xregs[ reg ];
                        for ( uint32_t e = 0; e < 16; e++ )
                            dst.set8( e, ( dst.get8( e ) == src.get8( e ) ) ? 0xff : 0 );
                        xregs[ reg ] = dst;
                        break;
                    }
                    case 0x76 | pfx66: // pcmpeqd
                    {
                        vec16_t src = fast_read_xmm<m32>( ip, modrm, rex, 0 );
                        vec16_t dst = xregs[ reg ];
                        for ( uint32_t e = 0; e < 4; e++ )
                            dst.set32( e, ( dst.get32( e ) == src.get32( e ) ) ? 0xffffffff : 0 );
                        xregs[ reg ] = dst;
                        break;
                    }
                    case 0xda | pfx66: // pminub
                    {
                        vec16_t src = fast_read_xmm<m32>( ip, modrm, rex, 0 );
                        vec16_t dst = xregs[ reg ];
                        for ( uint32_t e = 0; e < 16; e++ )
                            dst.set8( e, ( dst.get8( e ) < src.get8( e ) ) ? dst.get8( e ) : src.get8( e ) );
                        xregs[ reg ] = dst;
                        break;
                    }
                    case 0xd7 | pfx66: // pmovmskb
                    {
                        if ( modrm < 0xc0 )
                            goto leave;
                        // gather the high bit of each byte of a qword in the top byte of a product
                        vec16_t & src = xregs[ modrm_rm( modrm, rex ) ];
                        const uint64_t high_bits = 0x8080808080808080ull;
                        const uint64_t gather = 0x0002040810204081ull;
                        uint64_t lo = ( ( src.get64( 0 ) & high_bits ) * gather ) >> 56;
                        uint64_t hi = ( ( src.get64( 1 ) & high_bits ) * gather ) >> 56;
                        regs[ reg ].q = lo | ( hi << 8 );
                        break;
                    }
                    default: goto leave;
                }
                break;
            }

            default: goto leave;
        } //switch
    } //for

leave:
    settle_flags( lf );
    rip = (uint64_t) ( start - mbase );
    return count - 1;
} //run_fast

#endif //X64_FAST_TIER

#include "x64mmx.hxx"

uint64_t x64::run()
{
    uint64_t instruction_count = 0;

    // the constructor only sets the emulator's tracked x87_fpu_control_word; force the real
    // host FPU into that same state now, since library/runtime init (e.g. glibc's long double
    // handling) may have left the actual hardware control word out of sync with it.
    set_x87_control_word( x87_fpu_control_word );

    for ( ;; )
    {
        #ifdef X64_FAST_TIER
            if ( 0 == g_State )     // run as much as possible in the fast tier, then execute the instruction that stopped it here
                instruction_count += mode32 ? run_fast<true>() : run_fast<false>();
        #endif

        _instruction_start = rip;   // used by diagnostics and tracing. a store is cheaper than reading g_State twice

        instruction_count++;        // 14.7% of runtime including _prefix initialization below
        _prefix.All = 0;            // rex can be 0x40 through 0x4f to indicate high registers and 64-bit operands
                                    // size can be 0x66 (operand size 16). 0x67 for 32-bit addresses isn't required for test apps implemented
                                    // sse2_repeat can be 0xf2 or 0xf3 for SSE2 instructions or string repeat opcodes
                                    // segment can be 0x64 for fs: or 0x65 for gs:

        #ifndef NDEBUG
            if ( !is_address_valid( regs[ rsp ].q ) )
                emulator_hard_termination( *this, "stack pointer isn't set to a valid address:", regs[ rsp ].q );
            if ( rip < base )
                emulator_hard_termination( *this, "rip is lower than memory:", rip );
            if ( rip >= ( base + mem_size - stack_size ) )
                emulator_hard_termination( *this, "rip is higher than it should be:", rip );
            #if 0 // off by default for performance
            if ( mode32 ) // there is no impact if the high bits are set in mode32, but it's better to run clean
                for ( uint32_t r = 0; r < 8; r++ )
                    if ( 0 != ( 0xffffffff00000000 & regs[ r ].q ) )
                        emulator_hard_termination( *this, "32-bit register has high bits set:", r );
            #endif
        #endif

_prefix_is_set:

        if ( 0 != g_State )         // 1.1% of runtime
        {
            if ( g_State & stateEndEmulation )
            {
                g_State &= ~stateEndEmulation;
                break;
            }

            if ( ( g_State & stateTraceInstructions ) && tracer.IsEnabled() )
                trace_state();
        }

        uint8_t op = get_rip8();    // 18% of runtime

        switch( op )                // 20.7% of runtime setting up for the switch
        {
            case 0x00: case 0x08: case 0x10: case 0x18: case 0x20: case 0x28: case 0x30: case 0x38: // math r/m8, r8
            {
                decode_rm();
                uint8_t math = ( op >> 3 ) & 7;
                do_math( math, get_rm_ptr8(), get_reg8() );
                break;
            }
            case 0x01: case 0x09: case 0x11: case 0x19: case 0x21: case 0x29: case 0x31: case 0x39: // math r/m, r (32 or 64 bit depending on _rex.W)
            {
                decode_rm();
                uint8_t math = ( op >> 3 ) & 7;
                if ( _rex.W ) // if wide/64-bit
                {
                    uint64_t val = get_rm64();
                    do_math( math, &val, regs[ _reg ].q );
                    if ( 7 != math )
                        set_rm64( val );
                }
                else if ( 0x66 == _prefix.size )
                {
                    uint16_t val = get_rm16();
                    do_math( math, &val, regs[ _reg ].w );
                    if ( 7 != math )
                        set_rm16( val );
                }
                else
                {
                    uint32_t val = get_rm32();
                    do_math( math, &val, regs[ _reg ].d );
                    if ( 7 != math )
                        set_rm32( val );
                }
                break;
            }
            case 0x02: case 0x0a: case 0x12: case 0x1a: case 0x22: case 0x2a: case 0x32: case 0x3a: // math r8, rm/8. rex math r/m8 sign-extended to 64 bits
            {
                decode_rm();
                uint8_t math = ( op >> 3 ) & 7;
                do_math( math, get_reg_ptr8(), get_rm8() );
                break;
            }
            case 0x03: case 0x0b: case 0x13: case 0x1b: case 0x23: case 0x2b: case 0x33: case 0x3b: // math r, r/m (32 or 64 bit depending on _rex.W)
            {
                decode_rm();
                uint8_t math = ( op >> 3 ) & 7;
                if ( _rex.W ) // if wide/64-bit
                    do_math( math, & regs[ _reg ].q, get_rm64() );
                else if ( 0x66 == _prefix.size )
                    do_math( math, & regs[ _reg ].w, get_rm16() );
                else
                {
                    do_math( math, & regs[ _reg ].d, get_rm32() );
                    if ( 7 != math ) // don't mask the result on cmp
                        regs[ _reg ].q &= 0xffffffff;
                }
                break;
            }
            case 0x04: case 0x0c: case 0x14: case 0x1c: case 0x24: case 0x2c: case 0x34: case 0x3c: // math al, imm8
            {
                uint8_t math = ( op >> 3 ) & 7;
                uint8_t imm = get_rip8();
                do_math( math, & regs[ rax ].b, imm );
                break;
            }
            case 0x05: case 0x0d: case 0x15: case 0x1d: case 0x25: case 0x2d: case 0x35: case 0x3d: // math ax, imm16 / math eax, imm32 / math rax, se( imm32 )
            {
                uint8_t math = ( op >> 3 ) & 7;
                decode_rex();
                if ( _rex.W )
                {
                    int32_t imm = get_rip32();
                    do_math( math, & regs[ rax ].q, (uint64_t) imm );
                }
                else if ( 0x66 == _prefix.size )
                {
                    uint16_t imm = get_rip16();
                    uint16_t regval = regs[ rax ].w;
                    do_math( math, &regval, imm );
                    if ( 7 != math )
                        regs[ rax ].w = regval;
                }
                else
                {
                    uint32_t imm = get_rip32();
                    uint32_t regval = regs[ rax ].d;
                    do_math( math, &regval, imm );
                    if ( 7 != math )
                        regs[ rax ].q = regval;
                }
                break;
            }
            case 0x06: case 0x0e: case 0x16: case 0x1e: // push es, cs, ss, ds
            {
                if ( mode32 )
                    push( sregs[ ( op >> 3 ) & 3 ].w );
                else
                    unhandled();
                break;
            }
            case 0x07: case 0x17: case 0x1f: // pop es, ss, ds.  cs is invalid
            {
                if ( mode32 )
                    sregs[ ( op >> 3 ) & 3 ].q = pop();
                else
                    unhandled();
                break;
            }
            case 0x0f:
            {
                uint8_t op1 = get_rip8();

                if ( is_mmx( op1 ) )
                {
                    op_mmx( op1 );
                    break;
                }

                switch ( op1 )
                {
                    case 0x38: // three-byte opcode map 0F 38
                    {
                        uint8_t op2 = get_rip8();
                        decode_rm();

                        if ( 0xf0 == op2 || 0xf1 == op2 ) // movbe load/store
                        {
                            if ( 3 == _mod || 0 != _prefix.sse2_repeat )
                                unhandled();

                            if ( 0xf0 == op2 ) // register <- byte-swapped memory
                            {
                                if ( _rex.W )
                                    regs[ _reg ].q = flip_endian64( get_rm64() );
                                else if ( 0x66 == _prefix.size )
                                    regs[ _reg ].w = flip_endian16( get_rm16() );
                                else
                                    regs[ _reg ].q = flip_endian32( get_rm32() );
                            }
                            else // byte-swapped register -> memory
                            {
                                if ( _rex.W )
                                    set_rm64( flip_endian64( regs[ _reg ].q ) );
                                else if ( 0x66 == _prefix.size )
                                    set_rm16( flip_endian16( regs[ _reg ].w ) );
                                else
                                    set_rm32( flip_endian32( regs[ _reg ].d ) );
                            }
                        }
                        else if ( 0xf6 == op2 && ( 0x66 == _prefix.size || 0xf3 == _prefix.sse2_repeat ) ) // adcx/adox
                        {
                            bool use_of = ( 0xf3 == _prefix.sse2_repeat );
                            if ( use_of && 0 != _prefix.size )
                                unhandled();
                            if ( !use_of && 0 != _prefix.sse2_repeat )
                                unhandled();

                            if ( _rex.W )
                            {
                                uint64_t a = regs[ _reg ].q;
                                uint64_t b = get_rm64();
                                uint64_t cin = use_of ? ( flag_o() ? 1 : 0 ) : ( flag_c() ? 1 : 0 );
                                uint64_t partial = a + b;
                                uint64_t result = partial + cin;
                                bool carry = ( partial < a ) || ( result < partial );
                                regs[ _reg ].q = result;
                                if ( use_of )
                                    setflag_o( carry );
                                else
                                    setflag_c( carry );
                            }
                            else
                            {
                                uint32_t a = regs[ _reg ].d;
                                uint32_t b = get_rm32();
                                uint32_t cin = use_of ? ( flag_o() ? 1 : 0 ) : ( flag_c() ? 1 : 0 );
                                uint32_t partial = a + b;
                                uint32_t result = partial + cin;
                                bool carry = ( partial < a ) || ( result < partial );
                                regs[ _reg ].q = result;
                                if ( use_of )
                                    setflag_o( carry );
                                else
                                    setflag_c( carry );
                            }
                        }
                        else if ( 0x8a == op2 ) // movrs r8, m8
                        {
                            if ( mode32 || 3 == _mod || 0 != _prefix.size || 0 != _prefix.sse2_repeat )
                                unhandled();
                            set_reg8( get_rm8() );
                        }
                        else if ( 0x8b == op2 ) // movrs r16/r32/r64, m16/m32/m64
                        {
                            if ( mode32 || 3 == _mod || 0 != _prefix.sse2_repeat )
                                unhandled();
                            if ( _rex.W )
                                regs[ _reg ].q = get_rm64();
                            else if ( 0x66 == _prefix.size )
                                regs[ _reg ].w = get_rm16();
                            else
                                regs[ _reg ].q = get_rm32();
                        }
                        else if ( 0xf9 == op2 ) // movdiri m32/m64, r32/r64
                        {
                            if ( 3 == _mod || 0 != _prefix.size || 0 != _prefix.sse2_repeat )
                                unhandled();
                            if ( _rex.W )
                                set_rm64( regs[ _reg ].q );
                            else
                                set_rm32( regs[ _reg ].d );
                        }
                        else if ( 0xf8 == op2 && 0x66 == _prefix.size ) // movdir64b reg, m512
                        {
                            if ( 3 == _mod || 0 != _prefix.sse2_repeat )
                                unhandled();

                            uint64_t src = effective_address();
                            uint64_t dst = mode32 ? regs[ _reg ].d : regs[ _reg ].q;
                            uint8_t temp[ 64 ];
                            for ( uint32_t i = 0; i < 64; i++ )
                                temp[ i ] = getui8( src + i );
                            for ( uint32_t i = 0; i < 64; i++ )
                                setui8( dst + i, temp[ i ] );
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0:
                    {
                        decode_rm();
                        switch ( _reg )
                        {
                            case 4: { setflag_z( true ); break; } // verr r/m16
                            case 5: { setflag_z( true ); break; } // verw r/m16
                            default: { unhandled(); }
                        }
                        break;
                    }
                    case 5: // syscall  64-bit linux
                    {
                        emulator_invoke_svc( *this );
                        break;
                    }
                    case 0x10:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // movupd xmm1, xmm2/m128 move 128 bits of unaligned double from xmm2/mem to xmm1
                        {
                            xregs[ _reg ].setd( 0, get_rmxdouble( 0 ) );
                            xregs[ _reg ].setd( 1, get_rmxdouble( 1 ) );
                        }
                        else if ( 0xf2 == _prefix.sse2_repeat ) // movsd xmm1, xmm2/m64. move scalar double from source to xmm1
                        {
                            xregs[ _reg ].set64( 0, get_rmx64( 0 ) );
                            if ( 3 != _mod )
                                xregs[ _reg ].set64( 1, 0 );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // movss xmm1, xmm2/m32
                        {
                            xregs[ _reg ].set32( 0, get_rmx32( 0 ) );
                            if ( 3 != _mod )
                            {
                                xregs[ _reg ].set32( 1, 0 );
                                xregs[ _reg ].set64( 1, 0 );
                            }
                        }
                        else // movups xmm, xmm/m128. move unaligned 128 bits of single precision fp from xmm/mem to xmm
                        {
                            for ( uint32_t o = 0; o < 4; o++ )
                                xregs[ _reg ].set32( o, get_rmx32( o ) );
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x11:
                    {
                        decode_rm();
                        if ( 0xf2 == _prefix.sse2_repeat ) // movsd xmm1/m64, xmm2  move scalar double from xmm2 to xmm1/m64
                            set_rmx64( 0, xregs[ _reg ].get64( 0 ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // movss xmm1/m64, xmm2  move scalar float from xmm2 to xmm1/m64
                            set_rmx32( 0, xregs[ _reg ].get32( 0 ) );
                        else if ( 0x66 == _prefix.size ) // movupd xmm2/m128, xmm1  move 128 bits of doubles from xmm1 to xmm2/mem
                        {
                            set_rmx64( 0, xregs[ _reg ].get64( 0 ) );
                            set_rmx64( 1, xregs[ _reg ].get64( 1 ) );
                        }
                        else // movups xmm2/m128, xmm1   move 128 bits of unaligned packed single precision fp from xmm1 to xmm2/mem
                        {
                            for ( uint32_t o = 0; o < 4; o++ )
                                set_rmx32( o, xregs[ _reg ].get32( o ) );
                        }
                        if ( 3 == _rm )
                            trace_xreg( _reg );
                        break;
                    }
                    case 0x12:
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // movlpd xmm1, m64. moves double from m64 to low qword of xmm1 and doesn't touch high qword
                            xregs[ _reg ].set64( 0, get_rm64() );
                        else if ( 3 == _mod ) // movhlps xmm1, xmm2   move two packed floats from high qw of xmm2 to low qw of xmm1
                        {
                            xregs[ _reg ].set32( 0, get_rmx32( 2 ) );
                            xregs[ _reg ].set32( 1, get_rmx32( 3 ) );
                        }
                        else // movlps xmm1, m64   move two floats from m64 to low qw of xmm1. Same opcode as movhps but with memory as source read LOW floats
                        {
                            xregs[ _reg ].set32( 0, get_rmx32( 0 ) );
                            xregs[ _reg ].set32( 1, get_rmx32( 1 ) );
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x13:
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // movlpd m64, xmm1. moves double from low qword of xmm1 to m64
                            set_rmx64( 0, xregs[ _reg ].get64( 0 ) );
                        else   // movlps xmm1, m64   and movlps xmm1, xmm2
                            set_rmx32_2( xregs[ _reg ].get32( 0 ), xregs[ _reg ].get32( 1 ) );
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x14:
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // unpcklpd xmm1, xmm2/m128 unpack doubles from low of xmm1 and xmm2/m128 into low of xmm1 and high of xmm1
                            xregs[ _reg ].set64( 1, get_rmx64( 0 ) ); // don't copy low of xmm1 over itself
                        else // unpcklps xmm1, xmm2/m128 unpack singles from low of xmm1 and xmm2/m128
                        {
                            vec16_t src1 = xregs[ _reg ];
                            vec16_t target = xregs[ _reg ];
                            target.setf( 0, src1.getf( 0 ) );
                            target.setf( 1, get_rmxfloat( 0 ) );
                            target.setf( 2, src1.getf( 1 ) );
                            target.setf( 3, get_rmxfloat( 1 ) );
                            xregs[ _reg ] = target;
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x15:
                    {
                        decode_rm();
                        vec16_t src1 = xregs[ _reg ];
                        vec16_t & dst = xregs[ _reg ];
                        if ( 0x66 == _prefix.size ) // unpckhpd xmm1, xmm2/m128
                        {
                            dst.set64( 0, src1.get64( 1 ) );
                            dst.set64( 1, get_rmx64( 1 ) );
                        }
                        else // unpckhps xmm1, xmm2/m128
                        {
                            vec16_t target = xregs[ _reg ];
                            target.setf( 0, src1.getf( 2 ) );
                            target.setf( 1, get_rmxfloat( 2 ) );
                            target.setf( 2, src1.getf( 3 ) );
                            target.setf( 3, get_rmxfloat( 3 ) );
                            dst = target;
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x16:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // movhpd xmm1, m64. moves double from m64 to high qword of xmm1 and doesn't touch low qword
                            xregs[ _reg ].set64( 1, get_rm64() );
                        else // movlhps xmm1, xmm2/m64
                        {
                            xregs[ _reg ].set32( 2, get_rmx32( 0 ) );
                            xregs[ _reg ].set32( 3, get_rmx32( 1 ) );
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x17:
                    {
                        decode_rm();
                        vec16_t src1 = xregs[ _reg ];
                        if ( 0x66 == _prefix.size ) // movhpd m64, xmm1  moves double from high quadword to r/m
                            set_rmdouble( src1.getd( 1 ) );
                        else // movhps xmm2/m64, xmm1
                        {
                            set_rmxfloat( 0, src1.getf( 2 ) );
                            set_rmxfloat( 1, src1.getf( 3 ) );
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x18:
                    {
                        decode_rm();
                        switch ( _reg )
                        {
                            case 0: case 1: case 2: case 3: { break; } // prefetch cache hints
                            default: { unhandled(); }
                        }
                        break;
                    }
                    case 0x1e:
                    {
                        uint8_t op2 = getui8( rip );
                        if ( 0xfa == op2 ) // endbr64
                            rip++;
                        else if ( 0xfb == op2 ) // endbr32
                            rip++;
                        else
                        {
                            decode_rm();
                            if ( 1 == _reg )
                                { /* cet isn't implemented */ } // rdsspd/rdsspq
                            else
                                unhandled();
                        }
                        break;
                    }
                    case 0x1f: // nopl
                    {
                        decode_rm(); // any memory operand is valid. It's decoded but not referenced
                        if ( 3 == _mod || 0 != _reg )
                            unhandled();
                        break;
                    }
                    case 0x28: // movaps xmm, xmm/m128   move 4 aligned packed single precision fp values from xmm/m128 to xmm
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // movapd xmm1, xmm2/m128
                        {
                            vec16_t & dst = xregs[ _reg ];
                            dst.set64( 0, get_rmx64( 0 ) );
                            dst.set64( 1, get_rmx64( 1 ) );
                        }
                        else // movaps xmm, xmm/m128
                        {
                            vec16_t & dst = xregs[ _reg ];
                            dst.set32( 0, get_rmx32( 0 ) );
                            dst.set32( 1, get_rmx32( 1 ) );
                            dst.set32( 2, get_rmx32( 2 ) );
                            dst.set32( 3, get_rmx32( 3 ) );
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x29: // movaps xmm/m128, xmm   move 4 aligned packed single precision fp values from xmm1 to xmm2/m128
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0x66 == _prefix.size )
                            set_rmx64_2( xregs[ _reg ].get64( 0 ), xregs[ _reg ].get64( 1 ) );
                        else
                            set_rmx32_4( xregs[ _reg ].get32( 0 ), xregs[ _reg ].get32( 1 ), xregs[ _reg ].get32( 2 ), xregs[ _reg ].get32( 3 ) );
                        break;
                    }
                    case 0x2a:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                            unhandled();

                        if ( 0xf2 == _prefix.sse2_repeat )  // cvtsi2sd xmm1, r32/m32   convert dword or qword to scalar double
                            xregs[ _reg ].setd( 0, sse_from_int<double>( _rex.W ? (int64_t) get_rm64() : (int64_t) (int32_t) get_rm32() ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // cvtsi2ss xmm1, r32/m32
                            xregs[ _reg ].setf( 0, sse_from_int<float>( _rex.W ? (int64_t) get_rm64() : (int64_t) (int32_t) get_rm32() ) );
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x2c: // cvttsd2si r32/r64, xmm1/m64  convert scalar double to signed integer. truncate
                    {
                        decode_rm();
                        if ( 0xf2 == _prefix.sse2_repeat ) // cvttsd2si
                            regs[ _reg ].q = _rex.W ? sse_to_int<int64_t>( get_rmxdouble( 0 ), ROUNDING_MODE_TRUNCATE ) :
                                                      sse_to_int<int32_t>( get_rmxdouble( 0 ), ROUNDING_MODE_TRUNCATE );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // cvttss2si
                            regs[ _reg ].q = _rex.W ? sse_to_int<int64_t>( get_rmxfloat( 0 ), ROUNDING_MODE_TRUNCATE ) :
                                                      sse_to_int<int32_t>( get_rmxfloat( 0 ), ROUNDING_MODE_TRUNCATE );
                        else
                            unhandled();
                        break;
                    }
                    case 0x2d: // cvtsd2si r32/r64, xmm1/m64  convert scalar double to signed integer. current mxcsr rounding mode
                    {
                        decode_rm();
                        if ( 0xf2 == _prefix.sse2_repeat ) // cvtsd2si
                            regs[ _reg ].q = _rex.W ? sse_to_int<int64_t>( get_rmxdouble( 0 ), get_mxcsr_rounding_mode() ) :
                                                      sse_to_int<int32_t>( get_rmxdouble( 0 ), get_mxcsr_rounding_mode() );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // cvtss2si
                            regs[ _reg ].q = _rex.W ? sse_to_int<int64_t>( get_rmxfloat( 0 ), get_mxcsr_rounding_mode() ) :
                                                      sse_to_int<int32_t>( get_rmxfloat( 0 ), get_mxcsr_rounding_mode() );
                        else
                            unhandled();
                        break;
                    }
                    case 0x2e: // ucomisd xmm1, xmm2/m64 compare low doubles and set eflags accordingly. also ucomiss
                    {
                        decode_rm();
                        if ( 0 == _prefix.sse2_repeat )
                        {
                            if ( 0x66 == _prefix.size ) // ucomisd
                                set_eflags_from_fcc( sse_comi( xregs[ _reg ].getd( 0 ), get_rmxdouble( 0 ), false ) );
                            else // ucomiss
                                set_eflags_from_fcc( sse_comi( xregs[ _reg ].getf( 0 ), get_rmxfloat( 0 ), false ) );
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0x2f:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )// comisd xmm1, xmm2/m32  compare low double scalar values and set eflags
                            set_eflags_from_fcc( sse_comi( xregs[ _reg ].getd( 0 ), get_rmxdouble( 0 ), true ) );
                        else if ( 0 == _prefix.sse2_repeat ) // comiss xmm1, xmm2/m32  compare low float scalar values and set eflags
                            set_eflags_from_fcc( sse_comi( xregs[ _reg ].getf( 0 ), get_rmxfloat( 0 ), true ) );
                        else
                            unhandled();
                        break;
                    }
                    case 0x31: // rdtsc.  return cycle count in edx:eax. use instruction count instead, which is a reasonable proxy
                    {
                        regs[ rdx ].q = (uint32_t) ( instruction_count >> 32 );
                        regs[ rax ].q = (uint32_t) ( instruction_count & 0xffffffff );
                        break;
                    }
                    case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: // cmovcc reg, r/
                    case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
                    {
                        decode_rm();
                        if ( check_condition( op1 & 0xf ) )
                        {
                            if ( !_rex.W && 0x66 == _prefix.size )
                                regs[ _reg ].w = get_rm16(); // 16-bit writes preserve bits 16..63
                            else
                                regs[ _reg ].q = get_rm(); // 32-bit values are zero-extended
                        }
                        else if ( !_rex.W && 0x66 != _prefix.size )
                            regs[ _reg ].q = regs[ _reg ].d; // a 32-bit cmov zero-extends even when not taken
                        break;
                    }
                    case 0x50:
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0x66 == _prefix.size ) // movmskpd reg, xmm. extract 2-bit sign mask from xmm and store in reg. the upper bits are filled with zeroes
                        {
                            uint32_t val = highest_bit( xregs[ _rm ].get64( 0 ) );
                            val |= ( highest_bit( xregs[ _rm ].get64( 1 ) ) << 1 );
                            regs[ _reg ].q = val; // zero-extend the value
                        }
                        else // movmkps reg, xmm    extract 4-bit sign mask from xmm and store in reg
                        {
                            uint32_t val = highest_bit( xregs[ _rm ].get32( 0 ) );
                            val |= ( highest_bit( xregs[ _rm ].get32( 1 ) ) << 1 );
                            val |= ( highest_bit( xregs[ _rm ].get32( 2 ) ) << 2 );
                            val |= ( highest_bit( xregs[ _rm ].get32( 3 ) ) << 3 );
                            regs[ _reg ].q = val; // zero-extend the value
                        }
                        break;
                    }
                    case 0x51:
                    {
                        decode_rm();
                        vec16_t & dst = xregs[ _reg ];
                        if ( 0xf2 == _prefix.sse2_repeat ) // sqrtsd xmm1, xmm2/m64  sqrt of low double
                            dst.setd( 0, sse_fsqrt( get_rmxdouble( 0 ) ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // sqrtss xmm1 / xmm2/m32  sqrt of low float
                            dst.setf( 0, sse_fsqrt( get_rmxfloat( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // sqrtpd xmm1, xmm2/m128  compute sqrt of packed doubles
                        {
                            for ( uint32_t e = 0; e < 2; e++ )
                                dst.setd( e, sse_fsqrt( get_rmxdouble( e ) ) );
                        }
                        else if ( 0 == _prefix.sse2_repeat && 0 == _prefix.size ) // sqrtps xmm1, xmm2/m128. compute sqrt of packed singles
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                dst.setf( e, sse_fsqrt( get_rmxfloat( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x52:
                    {
                        decode_rm();
                        if ( 0 != _prefix.size )
                            unhandled();
                        if ( 0xf3 == _prefix.sse2_repeat ) // rsqrtss xmm1, xmm2/m32  compute reciprocal of square root of the float in xmm2/m32 and store result in xmm1
                            xregs[ _reg ].setf( 0, 1.0f / sqrtf( get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.sse2_repeat ) // rsqrtps xmm1, xmm2/m128  compute reciprocals of the square roots of the packed floats in xmm2/m128
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xregs[ _reg ].setf( e, 1.0f / sqrtf( get_rmxfloat( e ) ) );
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0x53:
                    {
                        decode_rm();
                        if ( 0 != _prefix.size )
                            unhandled();
                        if ( 0xf3 == _prefix.sse2_repeat ) // rcpss xmm1, xmm2/m32  compute reciprocal of the float in xmm2/m32 and store result in xmm1
                            xregs[ _reg ].setf( 0, 1.0f / get_rmxfloat( 0 ) );
                        else if ( 0 == _prefix.sse2_repeat ) // rcpps xmm1, xmm2/m128  compute reciprocals of the packed floats in xmm2/m128 and store results in xmm1
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xregs[ _reg ].setf( e, 1.0f / get_rmxfloat( e ) );
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0x54: // andpd xmm, xmm/m128   bitwise and. also andps
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // movapd xmm1, xmm2/m128
                        {
                            vec16_t & dst = xregs[ _reg ];
                            dst.set64( 0, dst.get64( 0 ) & get_rmx64( 0 ) );
                            dst.set64( 1, dst.get64( 1 ) & get_rmx64( 1 ) );
                        }
                        else // movaps xmm, xmm/m128
                        {
                            vec16_t & dst = xregs[ _reg ];
                            dst.set32( 0, dst.get32( 0 ) & get_rmx32( 0 ) );
                            dst.set32( 1, dst.get32( 1 ) & get_rmx32( 1 ) );
                            dst.set32( 2, dst.get32( 2 ) & get_rmx32( 2 ) );
                            dst.set32( 3, dst.get32( 3 ) & get_rmx32( 3 ) );
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x55: // andnpd/andnps xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        bool wide = ( 0x66 == _prefix.size );
                        vec16_t & dst = xregs[ _reg ];
                        if ( wide )
                            for ( uint32_t e = 0; e < 2; e++ )
                                dst.set64( e, ( ~dst.get64( e ) ) & get_rmx64( e ) );
                        else
                            for ( uint32_t e = 0; e < 4; e++ )
                                dst.set32( e, ( ~dst.get32( e ) ) & get_rmx32( e ) );
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x56: // orpd/orps xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        bool wide = ( 0x66 == _prefix.size );
                        vec16_t & dst = xregs[ _reg ];
                        if ( wide )
                            for ( uint32_t e = 0; e < 2; e++ )
                                dst.set64( e, dst.get64( e ) | get_rmx64( e ) );
                        else
                            for ( uint32_t e = 0; e < 4; e++ )
                                dst.set32( e, dst.get32( e ) | get_rmx32( e ) );
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x57: // xorpd/xorps xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        bool wide = ( 0x66 == _prefix.size );
                        vec16_t & dst = xregs[ _reg ];
                        if ( wide )
                            for ( uint32_t e = 0; e < 2; e++ )
                                dst.set64( e, dst.get64( e ) ^ get_rmx64( e ) );
                        else
                            for ( uint32_t e = 0; e < 4; e++ )
                                dst.set32( e, dst.get32( e ) ^ get_rmx32( e ) );
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x58:
                    {
                        decode_rm();
                        vec16_t & xmm1 = xregs[ _reg ];
                        if ( 0xf2 == _prefix.sse2_repeat ) // addsd xmm1, xmm2/m64
                            xmm1.setd( 0, sse_fadd( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // addpd xmm1, xmm2/m128   add packed double values
                        {
                            xmm1.setd( 0, sse_fadd( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, sse_fadd( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // addss xmm1, xmm2/m64
                            xmm1.setf( 0, sse_fadd( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // addps xmm1, xmm2/m128   add packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, sse_fadd( xmm1.getf( e ), get_rmxfloat( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x59:
                    {
                        decode_rm();
                        vec16_t & xmm1 = xregs[ _reg ];
                        if ( 0xf2 == _prefix.sse2_repeat ) // mulsd xmm1, xmm2/m64
                            xmm1.setd( 0, sse_fmul( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // mulpd xmm1, xmm2/m128   multiply packed double values
                        {
                            xmm1.setd( 0, sse_fmul( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, sse_fmul( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // mulss xmm1, xmm2/m64
                            xmm1.setf( 0, sse_fmul( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // mulps xmm1, xmm2/m128   multiply packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, sse_fmul( xmm1.getf( e ), get_rmxfloat( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x5a:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // cvtpd2ps xmm1, xmm2/m128   convert two packed doubles in 2 to two floats in 1
                        {
                            double val0 = get_rmxdouble( 0 );
                            double val1 = get_rmxdouble( 1 );
                            xregs[ _reg ].setf( 0, sse_cvtsd2ss( val0 ) );
                            xregs[ _reg ].setf( 1, sse_cvtsd2ss( val1 ) );
                            xregs[ _reg ].set64( 1, 0 ); // the high qword is zeroed
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // cvtss2sd xmm1, xmm2/m32   convert scalar float to scalar double
                            xregs[ _reg ].setd( 0, sse_cvtss2sd( get_rmxfloat( 0 ) ) );
                        else if ( 0xf2 == _prefix.sse2_repeat ) // cvtsd2ss xmm1, xmm2/m32   convert scalar double to scalar float
                            xregs[ _reg ].setf( 0, sse_cvtsd2ss( get_rmxdouble( 0 ) ) );
                        else // cvtps2pd xmm1, xmm2/m64 convert two packed floats in 2 to two packed doubles in 1
                        {
                            float val0 = get_rmxfloat( 0 );
                            float val1 = get_rmxfloat( 1 );
                            xregs[ _reg ].setd( 0, sse_cvtss2sd( val0 ) );
                            xregs[ _reg ].setd( 1, sse_cvtss2sd( val1 ) );
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x5b:
                    {
                        decode_rm();
                        vec16_t & xmm1 = xregs[ _reg ];
                        if ( 0x66 == _prefix.size ) // cvtps2dq xmm1, xmm2/m128   convert 4 packed floats to signed dwords using the mxcsr rounding mode
                        {
                            if ( 0 != _prefix.sse2_repeat )
                                unhandled();
                            uint8_t rounding = get_mxcsr_rounding_mode();
                            float f[ 4 ] = { get_rmxfloat( 0 ), get_rmxfloat( 1 ), get_rmxfloat( 2 ), get_rmxfloat( 3 ) };
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.set32( e, sse_to_int<int32_t>( f[ e ], rounding ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // cvttps2dq xmm1, xmm2/m128   convert 4 packed floats to signed dwords using trucation
                        {
                            xmm1.set32( 0, sse_to_int<int32_t>( get_rmxfloat( 0 ), ROUNDING_MODE_TRUNCATE ) );
                            xmm1.set32( 1, sse_to_int<int32_t>( get_rmxfloat( 1 ), ROUNDING_MODE_TRUNCATE ) );
                            xmm1.set32( 2, sse_to_int<int32_t>( get_rmxfloat( 2 ), ROUNDING_MODE_TRUNCATE ) );
                            xmm1.set32( 3, sse_to_int<int32_t>( get_rmxfloat( 3 ), ROUNDING_MODE_TRUNCATE ) );
                        }
                        else if ( 0 == _prefix.sse2_repeat ) // cvtdq2ps xmm1, xmm2/m128   convert 4 packed signed dwords from xmm2/m128 t 4 packed signed floats in xmm1
                        {
                            xmm1.setf( 0, sse_from_int<float>( (int32_t) get_rmx32( 0 ) ) );
                            xmm1.setf( 1, sse_from_int<float>( (int32_t) get_rmx32( 1 ) ) );
                            xmm1.setf( 2, sse_from_int<float>( (int32_t) get_rmx32( 2 ) ) );
                            xmm1.setf( 3, sse_from_int<float>( (int32_t) get_rmx32( 3 ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x5c:
                    {
                        decode_rm();
                        vec16_t & xmm1 = xregs[ _reg ];
                        if ( 0xf2 == _prefix.sse2_repeat ) // subsd xmm1, xmm2/m64
                            xmm1.setd( 0, sse_fsub( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // subpd xmm1, xmm2/m128   subtract packed double values
                        {
                            xmm1.setd( 0, sse_fsub( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, sse_fsub( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // subss xmm1, xmm2/m64
                            xmm1.setf( 0, sse_fsub( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // subps xmm1, xmm2/m128   subtract packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, sse_fsub( xmm1.getf( e ), get_rmxfloat( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x5d:
                    {
                        decode_rm();
                        vec16_t & xmm1 = xregs[ _reg ];
                        if ( 0xf2 == _prefix.sse2_repeat ) // minsd xmm1, xmm2/m64
                            xmm1.setd( 0, sse_min( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // minpd xmm1, xmm2/m128   minide packed double values
                        {
                            xmm1.setd( 0, sse_min( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, sse_min( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // minss xmm1, xmm2/m64
                            xmm1.setf( 0, sse_min( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // minps xmm1, xmm2/m128   minide packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, sse_min( xmm1.getf( e ), get_rmxfloat( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x5e:
                    {
                        decode_rm();
                        vec16_t & xmm1 = xregs[ _reg ];
                        if ( 0xf2 == _prefix.sse2_repeat ) // divsd xmm1, xmm2/m64
                            xmm1.setd( 0, sse_fdiv( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // divpd xmm1, xmm2/m128   divide packed double values
                        {
                            xmm1.setd( 0, sse_fdiv( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, sse_fdiv( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // divss xmm1, xmm2/m64
                            xmm1.setf( 0, sse_fdiv( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // divps xmm1, xmm2/m128   divide packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, sse_fdiv( xmm1.getf( e ), get_rmxfloat( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x5f:
                    {
                        decode_rm();
                        vec16_t & xmm1 = xregs[ _reg ];
                        if ( 0xf2 == _prefix.sse2_repeat ) // maxsd xmm1, xmm2/m64
                            xmm1.setd( 0, sse_max( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // maxpd xmm1, xmm2/m128   get max packed double values
                        {
                            xmm1.setd( 0, sse_max( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, sse_max( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // maxss xmm1, xmm2/m64
                            xmm1.setf( 0, sse_max( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // maxps xmm1, xmm2/m128   get max packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, sse_max( xmm1.getf( e ), get_rmxfloat( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x60: // punpcklbw xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 != _prefix.size || 0 != _prefix.sse2_repeat )
                            unhandled();
                        vec16_t xmm1 = xregs[ _reg ];
                        vec16_t target = xregs[ _reg ];
                        for ( uint32_t x = 0; x < 8; x++ )
                        {
                            target.set8( 2 * x, xmm1.get8( x ) );
                            target.set8( 2 * x + 1, get_rmx8( x ) );
                        }
                        xregs[ _reg ] = target;
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x61: // punpcklwd xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 != _prefix.size || 0 != _prefix.sse2_repeat )
                            unhandled();
                        vec16_t xmm1 = xregs[ _reg ];
                        vec16_t target = xregs[ _reg ];
                        for ( uint32_t x = 0; x < 4; x++ )
                        {
                            target.set16( 2 * x, xmm1.get16( x ) );
                            target.set16( 2 * x + 1, get_rmx16( x ) );
                        }
                        xregs[ _reg ] = target;
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x62: // punpckldq xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t target = xregs[ _reg ];
                            target.set32( 0, xregs[ _reg ].get32( 0 ) );
                            target.set32( 1, get_rmx32( 0 ) );
                            target.set32( 2, xregs[ _reg ].get32( 1 ) );
                            target.set32( 3, get_rmx32( 1 ) );
                            xregs[ _reg ] = target;
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x63:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // packsswb xmm1, xmm2/m128   convert 8 packed int16_t from xmm1 and xmm2/m128 into 16 packed int8_t using signed saturation
                        {
                            vec16_t src1 = xregs[ _reg ];
                            vec16_t target = xregs[ _reg ];
                            for ( uint32_t e = 0; e < 8; e++ )
                            {
                                target.set8( e, saturate_i16_to_i8( src1.get16( e ) ) );
                                target.set8( 8 + e, saturate_i16_to_i8( get_rmx16( e ) ) );
                            }
                            xregs[ _reg ] = target;
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x64: // pcmpgtb xmm1, xmm2/m128
                    {
                        decode_rm();
                        vec16_t dst = xregs[ _reg ];
                        if ( 0x66 == _prefix.size )
                        {
                            for ( uint32_t i = 0; i < 16; i++ )
                                xregs[ _reg ].set8( i, ( (int8_t) dst.get8( i ) > (int8_t) get_rmx8( i ) ) ? 0xff : 0 );
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0x65: // pcmpgtw xmm1, xmm2/m128
                    {
                        decode_rm();
                        vec16_t dst = xregs[ _reg ];
                        if ( 0x66 == _prefix.size )
                        {
                            for ( uint32_t i = 0; i < 8; i++ )
                                xregs[ _reg ].set16( i, ( (int16_t) dst.get16( i ) > (int16_t) get_rmx16( i ) ) ? 0xffff : 0 );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x66: // pcmpgtd xmm1, xmm2/m128
                    {
                        decode_rm();
                        vec16_t dst = xregs[ _reg ];
                        if ( 0x66 == _prefix.size )
                        {
                            for ( uint32_t i = 0; i < 4; i++ )
                                xregs[ _reg ].set32( i, ( (int32_t) dst.get32( i ) > (int32_t) get_rmx32( i ) ) ? ~0 : 0 );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x67: // packuswb xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t target = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 8; i++ )
                            {
                                target.set8( i, saturate_i16_to_ui8( xregs[ _reg ].get16( i ) ) );
                                target.set8( 8 + i, saturate_i16_to_ui8( get_rmx16( i ) ) );
                            }
                            xregs[ _reg ] = target;
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x68: // punpckhbw xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t target = xregs[ _reg ];
                            vec16_t & src1 = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 16; i += 2 )
                            {
                                target.set8( i, src1.get8( 8 + i / 2 ) );
                                target.set8( i + 1, get_rmx8( 8 + i / 2 ) );
                            }
                            xregs[ _reg ] = target;
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x69: // punpckhwd xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t dst = xregs[ _reg ];
                            vec16_t target = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 4; i++ )
                            {
                                target.set16( i * 2, dst.get16( i + 4 ) );
                                target.set16( i * 2 + 1, get_rmx16( i + 4 ) );
                            }
                            xregs[ _reg ] = target;
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x6a: // punpckhdq xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t target = xregs[ _reg ];
                            target.set32( 0, xregs[ _reg ].get32( 2 ) );
                            target.set32( 1, get_rmx32( 2 ) );
                            target.set32( 2, xregs[ _reg ].get32( 3 ) );
                            target.set32( 3, get_rmx32( 3 ) );
                            xregs[ _reg ] = target;
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x6b:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // packssdw xmm1, xmm2/m128  converts 4 packed dwords from xmm1 and xmm2/m128 into 8 packed signed word integers using signed saturation
                        {
                            vec16_t src1 = xregs[ _reg ];
                            vec16_t target = xregs[ _reg ];
                            for ( uint32_t e = 0; e < 4; e++ )
                            {
                                target.set16( e, saturate_i32_to_i16( src1.get32( e ) ) );
                                target.set16( 4 + e, saturate_i32_to_i16( get_rmx32( e ) ) );
                            }
                            xregs[ _reg ] = target;
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x6c: // punpcklqdq xmm, xmm/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t target = xregs[ _reg ];
                            target.set64( 0, xregs[ _reg ].get64( 0 ) );
                            target.set64( 1, get_rmx64( 0 ) );
                            xregs[ _reg ] = target;
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x6d: // punpckhqdq xmm, xmm/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            xregs[ _reg ].set64( 0, xregs[ _reg ].get64( 1 ) );
                            xregs[ _reg ].set64( 1, get_rmx64( 1 ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x6e: // movd xmm, r/m32   movq xmm, r/m64
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            xregs[ _reg ].zero();
                            if ( _rex.W )
                                xregs[ _reg ].set64( 0, get_rm64() );
                            else
                                xregs[ _reg ].set32( 0, get_rm32() );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x6f:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ||        // movdqa xmm1, xmm2/m128   move 128 bits of aligned packed integer values from xmm2/m128 to xmm1
                             0xf3 == _prefix.sse2_repeat )  // movdqu xmm1, xmm2/m128   move 128 bits of unaligned packed integer values from xmm2/m128 to xmm1
                        {
                            xregs[ _reg ].set64( 0, get_rmx64( 0 ) );
                            xregs[ _reg ].set64( 1, get_rmx64( 1 ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x70:
                    {
                        decode_rm();
                        uint8_t imm8 = get_rip8();
                        if ( 0xf2 == _prefix.sse2_repeat ) // pshuflw xmm1, xmm2/m128, imm8
                        {
                            vec16_t & dst = xregs[ _reg ];
                            vec16_t xmm1 = xregs[ _reg ];
                            uint64_t src0 = get_rmx64( 0 );
                            uint64_t src1 = get_rmx64( 1 );
                            for ( uint32_t x = 0; x < 4; x++ )
                                dst.set16( x, (uint16_t) ( src0 >> 16 * ( ( 3 & ( imm8 >> ( 2 * x ) ) ) ) ) );
                            dst.set64( 1, src1 );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // pshufhw xmm1, xmm2/m128, imm8
                        {
                            vec16_t & dst = xregs[ _reg ];
                            vec16_t xmm1 = xregs[ _reg ];
                            uint64_t src0 = get_rmx64( 0 );
                            uint64_t src1 = get_rmx64( 1 );
                            for ( uint32_t x = 4; x < 8; x++ )
                                dst.set16( x, (uint16_t) ( src1 >> 16 * ( ( 3 & ( imm8 >> ( 2 * ( x - 4 ) ) ) ) ) ) );
                            dst.set64( 0, src0 );
                        }
                        else if ( 0x66 == _prefix.size ) // pshufd xmm, xmm/m128, imm8
                        {
                            vec16_t target = xregs[ _reg ];
                            target.set32( 0, get_rmx32( imm8 & 3 ) );
                            target.set32( 1, get_rmx32( ( imm8 >> 2 ) & 3 ) );
                            target.set32( 2, get_rmx32( ( imm8 >> 4 ) & 3 ) );
                            target.set32( 3, get_rmx32( ( imm8 >> 6 ) & 3 ) );
                            xregs[ _reg ] = target;
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x71:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // counts past the size of an element clear it or fill it with the sign
                        {
                            uint8_t shift = get_rip8();
                            vec16_t target = xregs[ _rm ];
                            if ( 2 == _reg ) // psrlw right logical
                            {
                                for ( uint32_t x = 0; x < 8; x++ )
                                    target.set16( x, ( shift > 15 ) ? 0 : ( get_rmx16( x ) >> shift ) );
                            }
                            else if ( 4 == _reg ) // psraw xmm1, imm8 shift signed words
                            {
                                for ( uint32_t x = 0; x < 8; x++ )
                                    target.set16( x, ( (int16_t) get_rmx16( x ) ) >> get_min( shift, (uint8_t) 15 ) );
                            }
                            else if ( 6 == _reg ) // psllw
                            {
                                for ( uint32_t x = 0; x < 8; x++ )
                                    target.set16( x, ( shift > 15 ) ? 0 : ( get_rmx16( x ) << shift ) );
                            }
                            else
                                unhandled();
                            xregs[ _rm ] = target;
                        }
                        else
                            unhandled();
                        trace_xreg( _rm );
                        break;
                    }
                    case 0x72:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            uint8_t shift = get_rip8();

                            if ( 2 == _reg ) // psrld xmm1, imm8
                            {
                                for ( uint32_t x = 0; x < 4; x++ )
                                    xregs[ _rm ].set32( x, ( shift > 31 ) ? 0 : ( xregs[ _rm ].get32( x ) >> shift ) );
                            }
                            else if ( 4 == _reg ) // psrad arithmetic right
                            {
                                for ( uint32_t x = 0; x < 4; x++ )
                                    xregs[ _rm ].set32( x, ( (int32_t) xregs[ _rm ].get32( x ) ) >> get_min( shift, (uint8_t) 31 ) );
                            }
                            else if ( 6 == _reg ) // pslld xmm1, imm8  shift packed data left logical
                            {
                                for ( uint32_t x = 0; x < 4; x++ )
                                    xregs[ _rm ].set32( x, ( shift > 31 ) ? 0 : ( xregs[ _rm ].get32( x ) << shift ) );
                            }
                            else
                                unhandled();
                        }
                        else
                            unhandled();
                        trace_xreg( _rm );
                        break;
                    }
                    case 0x73:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            uint8_t shift = get_rip8();
                            if ( 2 == _reg ) // psrlq xmm1, imm8
                            {
                                vec16_t & r = xregs[ _rm ];
                                r.set64( 0, ( shift > 63 ) ? 0 : ( r.get64( 0 ) >> shift ) );
                                r.set64( 1, ( shift > 63 ) ? 0 : ( r.get64( 1 ) >> shift ) );
                            }
                            else if ( 3 == _reg ) // psrldq xmm1, imm8   shift dquad right logical
                            {
                                vec16_t & r = xregs[ _rm ];
                                if ( shift > 15 )
                                    r.zero();
                                else if ( 0 != shift )
                                {
                                    shift *= 8; // it's in bytes originally
                                    uint64_t low = r.get64( 0 );
                                    uint64_t high = r.get64( 1 );
                                    if ( shift >= 64 )
                                    {
                                        low = ( high >> ( shift - 64 ) );
                                        high = 0;
                                    }
                                    else
                                    {
                                        low >>= shift;
                                        low |= ( high << ( 64 - shift ) );
                                        high >>= shift;
                                    }
                                    r.set64( 0, low );
                                    r.set64( 1, high );
                                }
                            }
                            else if ( 6 == _reg ) // psllq xmm1, imm8
                            {
                                vec16_t & r = xregs[ _rm ];
                                r.set64( 0, ( shift > 63 ) ? 0 : ( r.get64( 0 ) << shift ) );
                                r.set64( 1, ( shift > 63 ) ? 0 : ( r.get64( 1 ) << shift ) );
                            }
                            else if ( 7 == _reg ) // pslldq xmm1, imm8   shift dquad left logical
                            {
                                vec16_t & r = xregs[ _rm ];
                                if ( shift > 15 )
                                    r.zero();
                                else if ( 0 != shift )
                                {
                                    shift *= 8; // it's in bytes originally
                                    uint64_t low = r.get64( 0 );
                                    uint64_t high = r.get64( 1 );
                                    if ( shift >= 64 )
                                    {
                                        high = low << ( shift - 64 );
                                        low = 0;
                                    }
                                    else
                                    {
                                        high <<= shift;
                                        high |= ( low >> ( 64 - shift ) );
                                        low <<= shift;
                                    }
                                    r.set64( 0, low );
                                    r.set64( 1, high );
                                }
                            }
                            else
                                unhandled();
                        }
                        else
                            unhandled();
                        trace_xreg( _rm );
                        break;
                    }
                    case 0x74:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // pcmpeqb xmm, xmm/m128   compare packed bytes in rm to r for equality. if eq, set byte to 1s else 0
                        {
                            for ( uint32_t x = 0; x < 16; x++ )
                                xregs[ _reg ].set8( x, ( xregs[ _reg ].get8( x ) == get_rmx8( x ) ) ? 0xff : 0 );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x75:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // pcmpeqw xmm/m128, xmm   compare packed words in xmm/m128 and xmm1 for equality
                        {
                            for ( uint32_t x = 0; x < 8; x++ )
                                xregs[ _reg ].set16( x, ( xregs[ _reg ].get16( x ) == get_rmx16( x ) ) ? 0xffff : 0 );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x76:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // pcmpeqd xmm/m128, xmm   compare packed doublewords in xmm/m128 and xmm1 for equality
                        {
                            for ( uint32_t x = 0; x < 4; x++ )
                                xregs[ _reg ].set32( x, ( xregs[ _reg ].get32( x ) == get_rmx32( x ) ) ? 0xffffffff : 0 );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x7e:
                    {
                        if ( 0xf3 == _prefix.sse2_repeat ) // movq xmm, xmm
                        {
                            decode_rm();
                            xregs[ _reg ].set64( 0, get_rmx64( 0 ) );
                            xregs[ _reg ].set64( 1, 0 ); // clear the high qword
                            trace_xreg( _reg );
                        }
                        else if ( 0x66 == _prefix.size ) // mov r/m, xmm
                        {
                            decode_rm();
                            if ( _rex.W )
                                set_rm64( xregs[ _reg ].get64( 0 ) );
                            else
                                set_rm32( xregs[ _reg ].get32( 0 ) );
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0x7f:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size || 0xf3 == _prefix.sse2_repeat ) // movdqa xmm2/m128, xmm1   move aligned packed integer values. or movdqu (unaligned)
                            set_rmx64_2( xregs[ _reg ].get64( 0 ), xregs[ _reg ].get64( 1 ) );
                        else
                            unhandled();
                        if ( 3 == _mod )
                            trace_xreg( _rm );
                        break;
                    }
                    case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87: // jcc rel32
                    case 0x88: case 0x89: case 0x8a: case 0x8b: case 0x8c: case 0x8d: case 0x8e: case 0x8f:
                    {
                        int32_t offset = (int32_t) get_rip32();
                        if ( check_condition( op1 & 0xf ) )
                            rip += offset;
                        break;
                    }
                    case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: // setcc
                    case 0x98: case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
                    {
                        decode_rm();
                        set_rm8( check_condition( op1 & 0xf ) );
                        break;
                    }
                    case 0xa2: // cpuid
                    {
                        if ( 0 == regs[ rax ].q ) // if it's not GenuineIntel then sse2 won't be used in glibc for 32-bit apps
                        {
                            regs[ rax ].q = 7;           // highest supported basic CPUID leaf
                            regs[ rbx ].q = 0x756e6547;  // Genu
                            regs[ rdx ].q = 0x49656e69;  // ineI
                            regs[ rcx ].q = 0x6c65746e;  // ntel
                        }
                        else if ( 1 == regs[ rax ].q )
                        {
                            regs[ rbx ].q = 0;

                            const uint32_t bitMOVBE = 1u << 22;
                            const uint32_t bitPOPCNT = 1u << 23;
                            const uint32_t bitRDRAND = 1u << 30;
                            regs[ rcx ].q = bitMOVBE | bitPOPCNT | bitRDRAND;

                            const uint32_t bitFPU = 1 << 0;         // x87
                            const uint32_t bitTSC = 1 << 4;         // rdtsc
                            const uint32_t bitCX8 = 1 << 8;         // cpmxchg8b
                            const uint32_t bitCMOV = 1 << 15;       // cmov
                            const uint32_t bitMMX = 1 << 23;        // mmx
                            const uint32_t bitSSE = 1 << 25;        // sse. glibc's fesetround() only sets the rounding mode in mxcsr if this is set
                            const uint32_t bitSSE2 = 1 << 26;       // sse2. for 32-bit string operations in the emulator, sse2 is about 50% faster realtime and executes about half the instructions.
                            regs[ rdx ].q = bitFPU | bitTSC | bitCX8 | bitCMOV | bitMMX | bitSSE | bitSSE2;
                        }
                        else if ( 7 == regs[ rax ].d )
                        {
                            uint32_t subleaf = regs[ rcx ].d;
                            regs[ rax ].q = 1; // highest supported subleaf
                            regs[ rbx ].q = 0;
                            regs[ rcx ].q = 0;
                            regs[ rdx ].q = 0;

                            if ( 0 == subleaf )
                            {
                                const uint32_t bitBMI1 = 1u << 3;
                                const uint32_t bitBMI2 = 1u << 8;
                                const uint32_t bitERMS = 1u << 9;       // enhanced REP MOVSB/STOSB
                                const uint32_t bitRDSEED = 1u << 18;
                                const uint32_t bitADX = 1u << 19;
                                const uint32_t bitMOVDIRI = 1u << 27;
                                const uint32_t bitMOVDIR64B = 1u << 28;
                                const uint32_t bitFSRM = 1u << 4;       // fast short REP MOVSB

                                regs[ rbx ].q = bitBMI1 | bitBMI2 | bitERMS | bitRDSEED | bitADX;
                                regs[ rcx ].q = bitMOVDIRI | bitMOVDIR64B;
                                regs[ rdx ].q = bitFSRM;
                            }
                            else if ( 1 == subleaf )
                            {
                                const uint32_t bitCMPCCXADD = 1u << 7;
                                const uint32_t bitMOVRS = 1u << 31;
                                regs[ rax ].q = bitCMPCCXADD | bitMOVRS;
                            }
                        }
                        else if ( 0x80000000 == regs[ rax ].d )
                        {
                            regs[ rax ].q = 0x80000001;
                            regs[ rbx ].q = 0;
                            regs[ rcx ].q = 0;
                            regs[ rdx ].q = 0;
                        }
                        else if ( 0x80000001 == regs[ rax ].d )
                        {
                            const uint32_t bitLAHF = 1u << 0;
                            const uint32_t bitABM = 1u << 5; // lzcnt (Advanced Bit Manipulation)
                            regs[ rax ].q = 0;
                            regs[ rbx ].q = 0;
                            regs[ rcx ].q = bitLAHF | bitABM;
                            regs[ rdx ].q = 0;
                        }
                        else if ( 2 == regs[ rax ].d )
                        {
                            // One iteration. Match the cache geometry in leaf 4:
                            // 32 KiB L1 data and instruction, 256 KiB L2, 2 MiB L3.
                            // Older glibc needs a nonzero cache size to size large copies.
                            regs[ rax ].q = 1;
                            regs[ rbx ].q = 0x2521302c;
                            regs[ rcx ].q = 0;
                            regs[ rdx ].q = 0;
                        }
                        else if ( 4 == regs[ rax ].d )
                        {
                            struct cache_geometry
                            {
                                uint32_t type;
                                uint32_t level;
                                uint32_t sets;
                            };
                            static constexpr cache_geometry caches[] = {
                                { 1, 1,   64 }, // L1 data
                                { 2, 1,   64 }, // L1 instruction
                                { 3, 2,  512 }, // L2 unified
                                { 3, 3, 4096 }, // L3 unified
                            };
                            const uint32_t subleaf = regs[ rcx ].d;
                            regs[ rax ].q = 0;
                            regs[ rbx ].q = 0;
                            regs[ rcx ].q = 0;
                            regs[ rdx ].q = 0;
                            if ( subleaf < sizeof( caches ) / sizeof( caches[ 0 ] ) )
                            {
                                const cache_geometry & cache = caches[ subleaf ];
                                // Self-initializing caches on one virtual core.
                                regs[ rax ].q = cache.type | ( cache.level << 5 ) | ( 1u << 8 );
                                // Eight ways, one partition, and 64-byte lines.
                                regs[ rbx ].q = ( 7u << 22 ) | 63u;
                                regs[ rcx ].q = cache.sets - 1;
                            }
                        }
                        else if ( regs[ rax ].d <= 7 )
                        {
                            // Leaf 0 advertises basic leaves through 7. Return an empty
                            // result for the advertised leaves we do not otherwise model.
                            regs[ rax ].q = 0;
                            regs[ rbx ].q = 0;
                            regs[ rcx ].q = 0;
                            regs[ rdx ].q = 0;
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0xa3: // bt r/m, r 16/32/64  bit test
                    {
                        op_btX( op1 );
                        break;
                    }
                    case 0xa4: // shld r/m, r, imm
                    case 0xa5: // shld r/m, r, cl
                    case 0xac: // shrd r/m, r, imm
                    case 0xad: // shrd r/m, r, cl
                    {
                        decode_rm();
                        uint8_t count = ( op1 & 1 ) ? regs[ rcx ].b : get_rip8();
                        count &= _rex.W ? 0x3f : 0x1f;
                        if ( 0 == count )
                        {
                            // A masked zero count preserves every flag and the value, but a 32-bit
                            // register destination is still zero-extended.
                            if ( !_rex.W && 0x66 != _prefix.size && 3 == _mod )
                                regs[ _rm ].q = regs[ _rm ].d;
                            break;
                        }
                        bool right = ( 0 != ( op1 & 8 ) );
                        auto shift = [&]( auto original, auto source )
                        {
                            using T = decltype( original );
                            const uint8_t width = sizeof( T ) * 8;
                            // A count beyond the operand width has architecturally undefined results.
                            if ( count > width )
                                return original;
                            T result = ( count == width ) ? source : right ?
                                (T) ( ( original >> count ) | ( source << ( width - count ) ) ) :
                                (T) ( ( original << count ) | ( source >> ( width - count ) ) );
                            setflag_c( get_bit( original, right ? count - 1 : width - count ) );
                            set_PSZ( result );
                            if ( 1 == count )
                                setflag_o( highest_bit( original ) != highest_bit( result ) );
                            return result;
                        };
                        if ( _rex.W )
                            set_rm64( shift( get_rm64(), regs[ _reg ].q ) );
                        else if ( 0x66 == _prefix.size )
                            set_rm16( shift( get_rm16(), regs[ _reg ].w ) );
                        else
                            set_rm32( shift( get_rm32(), regs[ _reg ].d ) );
                        break;
                    }
                    case 0xab: // bts r/m, r 16/32/64 bit test and set
                    {
                        op_btX( op1 );
                        break;
                    }
                    case 0xae: // stmxcsr / ldmxcsr
                    {
                        uint8_t imm = getui8( rip );
                        if ( 0xe8 == imm || 0xf0 == imm || 0xf8 == imm ) // lfence / mfence / sfence
                            rip++; // do nothing
                        else
                        {
                            decode_rm();
                            if ( _reg <= 1 && _mod < 3 && 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // fxsave / fxrstor m512byte
                            {
                                if ( 0 == _reg )
                                    x87_fxsave( effective_address() );
                                else
                                    x87_fxrstor( effective_address() );
                            }
                            else if ( 2 == _reg )
                                mxcsr = get_rm32();
                            else if ( 3 == _reg )
                                set_rm32( mxcsr );
                            else if ( 7 == _reg && _mod < 3 && 0 == _prefix.size && 0 == _prefix.sse2_repeat )
                                {} // clflush m8. there is no cache to flush
                            else
                                unhandled();
                        }
                        break;
                    }
                    case 0xaf: // imul r, r/m  in 16, 32, and 64
                    {
                        decode_rm();

                        if ( _rex.W ) // 64-bit
                        {
                            int64_t resultHigh = 0;
                            uint64_t resultLow = CMultiply128::mul_s64_s64( (int64_t) regs[ _reg ].q, (int64_t) get_rm64(), &resultHigh );
                            regs[ _reg ].q = resultLow;
                            int64_t expectedHigh = ( (int64_t) resultLow < 0 ) ? -1 : 0;
                            setflag_CO( resultHigh != expectedHigh ); // SF/ZF/AF/PF undefined
                        }
                        else if ( 0x66 == _prefix.size ) // 16-bit
                        {
                            int32_t result32 = (int32_t) (int16_t) regs[ _reg ].w * (int32_t) (int16_t) get_rm16();
                            uint16_t result16 = (uint16_t) result32;
                            regs[ _reg ].q = ( regs[ _reg ].q & ~ (uint64_t) 0xffff ) | result16;
                            setflag_CO( result32 != (int32_t) (int16_t) result16 ); // SF/ZF/AF/PF undefined
                        }
                        else // 32-bit
                        {
                            int64_t result64 = (int64_t) (int32_t) regs[ _reg ].d * (int64_t) (int32_t) get_rm32();
                            uint32_t result32 = (uint32_t) result64;
                            regs[ _reg ].q = result32;
                            setflag_CO( result64 != (int64_t) (int32_t) result32 ); // SF/ZF/AF/PF undefined
                        }
                        break;
                    }
                    case 0xb0: // cmpxchg r/m8, r8
                    {
                        decode_rm();
                        uint8_t val = get_rm8();
                        op_sub<uint8_t>( regs[ rax ].b, val ); // for the flags
                        if ( val == regs[ rax ].b )
                        {
                            set_rm8( get_reg8() );
                        }
                        else
                        {
                            regs[ rax ].b = val;
                        }
                        break;
                    }
                    case 0xb1: // cmpxchg r/m, r   16, 32, 64 compare ax with r/m
                    {
                        decode_rm();
                        if ( _rex.W )
                        {
                            uint64_t val = get_rm64();
                            op_sub<uint64_t>( regs[ rax ].q, val ); // for the flags
                            if ( val == regs[ rax ].q )
                            {
                                set_rm64( regs[ _reg ].q );
                            }
                            else
                            {
                                regs[ rax ].q = val;
                            }
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            uint16_t val = get_rm16();
                            op_sub<uint16_t>( regs[ rax ].w, val ); // for the flags
                            if ( val == regs[ rax ].w )
                            {
                                set_rm16( regs[ _reg ].w );
                            }
                            else
                            {
                                regs[ rax ].w = val;
                            }
                        }
                        else
                        {
                            uint32_t val = get_rm32();
                            op_sub<uint32_t>( regs[ rax ].d, val ); // for the flags
                            if ( val == regs[ rax ].d )
                            {
                                set_rm32( regs[ _reg ].d );
                            }
                            else
                            {
                                regs[ rax ].q = val;
                            }
                        }
                        break;
                    }
                    case 0xb3: // btr r/m, r  (16, 32, 64 bit test and reset)
                    {
                        op_btX( op1 );
                        break;
                    }
                    case 0xb6: // movzx reg, r/m8
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                            regs[ _reg ].w = get_rm8();
                        else
                            regs[ _reg ].q = get_rm8();
                        break;
                    }
                    case 0xb7: // movzx reg, r/m16
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                            unhandled();
                        regs[ _reg ].q = get_rm16();
                        break;
                    }
                    case 0xb8:
                    {
                        if ( 0xf3 == _prefix.sse2_repeat ) // popcnt
                        {
                            decode_rm();
                            uint8_t val = bit_count( get_rm() );
                            if ( 0x66 == _prefix.size )
                                regs[ _reg ].w = val; // don't 0-extend for 16-bit results
                            else
                                regs[ _reg ].q = val; // 0-extend
                            reset_CPAZSO();
                            setflag_z( 0 == val );
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0xba: // btX r/m, imm8  (16, 32, 64 bit test)
                    {
                        decode_rm();
                        uint8_t imm = get_rip8();

                        if ( _reg < 4 || _reg > 7 ) // 4 = bt, 5 = bts, 6 = btr, 7 = btc
                            unhandled();

                        if ( _rex.W )
                        {
                            uint64_t bit = 1ull << ( imm & 0x3f );
                            uint64_t val = get_rm64();
                            setflag_c( val & bit );
                            if ( 5 == _reg ) // bts r/m, imm8  (64 bit test and set)
                                set_rm64( val | bit );
                            else if ( 6 == _reg ) // btr r/m, imm8  (64 bit test and reset)
                                set_rm64( val & ~bit );
                            else if ( 7 == _reg )  // btc r/m, imm8  (64 bit test and complement)
                                set_rm64( val ^ bit );
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            uint16_t bit = 1 << ( imm & 0xf );
                            uint16_t val = get_rm16();
                            setflag_c( val & bit );
                            if ( 5 == _reg ) // bts r/m, imm8  (16 bit test and set)
                                set_rm16( val | bit );
                            else if ( 6 == _reg ) // btr r/m, imm8  (16 bit test and reset)
                                set_rm16( val & ~bit );
                            else if ( 7 == _reg )  // btc r/m, imm8  (16 bit test and complement)
                                set_rm16( val ^ bit );
                        }
                        else
                        {
                            uint32_t bit = 1 << ( imm & 0x1f );
                            uint32_t val = get_rm32();
                            setflag_c( val & bit );
                            if ( 5 == _reg ) // bts r/m, imm8  (32 bit test and set)
                                set_rm32( val | bit );
                            else if ( 6 == _reg ) // btr r/m, imm8  (32 bit test and reset)
                                set_rm32( val & ~bit );
                            else if ( 7 == _reg )  // btc r/m, imm8  (32 bit test and complement)
                                set_rm32( val ^ bit );
                        }
                        break;
                    }
                    case 0xbb: // btc r/m, r  (16, 32, 64 bit test and complement)
                    {
                        op_btX( op1 );
                        break;
                    }
                    case 0xbc: // bsf/tzcnt r, r/m   16, 32, 64
                    {
                        decode_rm();
                        uint64_t val = get_rm();

                        if ( 0xf3 == _prefix.sse2_repeat ) // tzcnt
                        {
                            uint8_t width = op_width();
                            uint8_t count = 0;
                            uint8_t bit_count = (uint8_t) ( width * 8 );

                            while ( count < bit_count && 0 == ( val & 1 ) )
                            {
                                count++;
                                val >>= 1;
                            }

                            if ( 2 == width )
                                regs[ _reg ].w = count; // don't zero-extend 16-bit results
                            else
                                regs[ _reg ].q = count; // zero-extend 32-bit results

                            setflag_c( count == bit_count );
                            setflag_z( 0 == count );
                        }
                        else
                        {
                            setflag_z( 0 == val );
                            if ( 0 != val )
                            {
                                uint64_t result = bitscan( val );
                                if ( 2 == op_width() )
                                    regs[ _reg ].w = (uint16_t) result;
                                else
                                    regs[ _reg ].q = result;
                            }
                        }
                        break;
                    }
                    case 0xbd: // bsr/lzcnt r, r/m   16, 32, 64
                    {
                        decode_rm();
                        uint64_t val = get_rm();

                        if ( 0xf3 == _prefix.sse2_repeat ) // lzcnt
                        {
                            uint8_t width = op_width();
                            uint64_t bit = ( 8 == width ) ? 0x8000000000000000ull :
                                           ( 4 == width ) ? 0x80000000ull : 0x8000ull;
                            uint8_t count = 0;

                            while ( 0 != bit && 0 == ( val & bit ) )
                            {
                                count++;
                                bit >>= 1;
                            }

                            if ( 2 == width )
                                regs[ _reg ].w = count; // don't zero-extend 16-bit results
                            else
                                regs[ _reg ].q = count; // zero-extend 32-bit results

                            setflag_c( 0 == val );
                            setflag_z( 0 == count );
                        }
                        else
                        {
                            setflag_z( 0 == val );
                            if ( 0 != val )
                            {
                                uint64_t result = bitscan_reverse( val );
                                if ( 2 == op_width() )
                                    regs[ _reg ].w = (uint16_t) result;
                                else
                                    regs[ _reg ].q = result;
                            }
                        }
                        break;
                    }
                    case 0xbe: // movsx r, r/m. 16/32/64 from 8
                    {
                        decode_rm();
                        int8_t val = get_rm8();
                        if ( _rex.W )
                            regs[ _reg ].q = (uint64_t) val;
                        else if ( 0x66 == _prefix.size )
                            regs[ _reg ].w = (uint16_t) (int16_t) val;
                        else
                            regs[ _reg ].q = (uint32_t) val;
                        break;
                    }
                    case 0xbf: // movsx r, r/m. 16/32/64 from 8
                    {
                        decode_rm();
                        int16_t val = get_rm16();
                        if ( _rex.W )
                            regs[ _reg ].q = (int64_t) val;
                        else if ( 0x66 == _prefix.size )
                            unhandled();
                        else
                            regs[ _reg ].q = (uint32_t) val;
                        break;
                    }
                    case 0xc0: // xadd r/m8, r8
                    {
                        decode_rm();
                        uint8_t val = get_reg8();
                        set_reg8( get_rm8() );
                        set_rm8( op_add<uint8_t>( get_rm8(), val ) );
                        break;
                    }
                    case 0xc1: // xadd r/m, r  16/32/64
                    {
                        decode_rm();
                        if ( _rex.W )
                        {
                            uint64_t val = regs[ _reg ].q;
                            regs[ _reg ].q = get_rm64();
                            set_rm64( op_add<uint64_t>( get_rm64(), val ) );
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            uint16_t val = regs[ _reg ].w;
                            regs[ _reg ].w = get_rm16();
                            set_rm16( op_add<uint16_t>( get_rm16(), val ) );
                        }
                        else
                        {
                            uint32_t val = regs[ _reg ].d;
                            regs[ _reg ].q = get_rm32();
                            set_rm32( op_add<uint32_t>( get_rm32(), val ) );
                        }
                        break;
                    }
                    case 0xc2: // cmpps / cmppd / cmpsd / cmpss xmm1, xmm2/m128, imm8   compare floats/doubles using bits2:0 of imm8 as a comparison predicate
                    {
                        decode_rm();
                        uint8_t imm = get_rip8();
                        vec16_t & xmm1 = xregs[ _reg ];

                        if ( 0x66 == _prefix.size ) // packed double
                            for ( uint32_t e = 0; e < 2; e++ )
                                xmm1.set64( e, ( floating_comparison_true( xmm1.getd( e ), get_rmxdouble( e ), imm ) ) ? ~0ull : 0ull );
                        else if ( 0xf2 == _prefix.sse2_repeat ) // scalar double
                            xmm1.set64( 0, ( floating_comparison_true( xmm1.getd( 0 ), get_rmxdouble( 0 ), imm ) ) ? ~0ull : 0ull );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // scalar single
                            xmm1.set32( 0, ( floating_comparison_true( xmm1.getf( 0 ), get_rmxfloat( 0 ), imm ) ) ? ~0 : 0 );
                        else // packed single
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.set32( e, ( floating_comparison_true( xmm1.getf( e ), get_rmxfloat( e ), imm ) ) ? ~0 : 0 );
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xc4:
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        uint8_t imm = get_rip8();
                        vec16_t & xmm1 = xregs[ _reg ];
                        uint16_t val = ( 3 == _mod ) ? (uint16_t) regs[ _rm ].d : get_rm16();
                        if ( 0x66 == _prefix.size ) // pinsrw xmm, r32/m16, imm8
                            xmm1.set16( imm & 7, val );
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xc5: // pextrw reg, xmm, imm8
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                            regs[ _reg ].q = xregs[ _rm ].get16( get_rip8() );
                        else
                            unhandled();
                        break;
                    }
                    case 0xc6:
                    {
                        decode_rm();
                        uint8_t imm8 = get_rip8();
                        if ( 0x66 == _prefix.size ) // shufpd xmm, xmm/m128, imm8
                        {
                            vec16_t src1 = xregs[ _reg ];
                            vec16_t target = xregs[ _reg ];

                            if ( 0 == ( imm8 & 1 ) ) // dst[ low ] = src1[ low ]
                                target.set64( 0, src1.get64( 0 ) );
                            else // dst[ low ] = src1[ high ]
                                target.set64( 0, src1.get64( 1 ) );

                            if ( 0 == ( imm8 & 2 ) ) // dst[ high ] = src2[ low ]
                                target.set64( 1, get_rmx64( 0 ) );
                            else // dst[ high] = src2[ high ]
                                target.set64( 1, get_rmx64( 1 ) );

                            xregs[ _reg ] = target;
                        }
                        else // shufps xmm, xmm/m128, imm8
                        {
                            vec16_t src1 = xregs[ _reg ];
                            vec16_t target = xregs[ _reg ];
                            target.set32( 0, src1.get32( imm8 & 3 ) );
                            target.set32( 1, src1.get32( ( imm8 >> 2 ) & 3 ) );
                            target.set32( 2, get_rmx32( ( imm8 >> 4 ) & 3 ) );
                            target.set32( 3, get_rmx32( ( imm8 >> 6 ) & 3 ) );
                            xregs[ _reg ] = target;
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xc7:
                    {
                        decode_rm();
                        if ( 1 == _reg )
                        {
                            if ( _rex.W ) // cmpxchg16b m128.  compare rdx:rax with m128. if equal, set zf and load rcx:rbx into m128. else, clear zf and load m128 into rdx:rax
                            {
                                uint64_t ea = effective_address();
                                uint64_t lo = getui64( ea );
                                uint64_t hi = getui64( ea + 8 );
                                if ( ( regs[ rax ].q == lo ) && ( regs[ rdx ].q == hi ) )
                                {
                                    setflag_z( true );
                                    setui64( ea, regs[ rbx ].q );
                                    setui64( ea + 8, regs[ rcx ].q );
                                }
                                else
                                {
                                    setflag_z( false );
                                    regs[ rax ].q = lo;
                                    regs[ rdx ].q = hi;
                                }
                            }
                            else         // cmpxchg8b m64.    compare edx:eax with m64.  if equal, set zf and load ecx:ebx into m64.  else, clear zf and load m64 into edx:eax
                            {
                                uint64_t ea = effective_address();
                                uint32_t lo = getui32( ea );
                                uint32_t hi = getui32( ea + 4 );
                                if ( ( regs[ rax ].d == lo ) && ( regs[ rdx ].d == hi ) )
                                {
                                    setflag_z( true );
                                    setui32( ea, regs[ rbx ].d );
                                    setui32( ea + 4, regs[ rcx ].d );
                                }
                                else
                                {
                                    setflag_z( false );
                                    regs[ rax ].q = lo; // zero-extend
                                    regs[ rdx ].q = hi;
                                }
                            }
                        }
                        else if ( 6 == _reg || 7 == _reg ) // rdrand / rdseed
                        {
                            if ( 3 != _mod || 0 != _prefix.sse2_repeat )
                                unhandled();
                            static uint64_t random_state = 0x9e3779b97f4a7c15ULL;
                            random_state ^= random_state >> 12;
                            random_state ^= random_state << 25;
                            random_state ^= random_state >> 27;
                            uint64_t value = random_state * 0x2545f4914f6cdd1dULL;
                            if ( _rex.W )
                                regs[ _rm ].q = value;
                            else if ( 0x66 == _prefix.size )
                                regs[ _rm ].w = (uint16_t) value;
                            else
                                regs[ _rm ].q = (uint32_t) value;
                            reset_CPAZSO();
                            setflag_c( true );
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0xc8: case 0xc9: case 0xca: case 0xcb: case 0xcc: case 0xcd: case 0xce: case 0xcf: // bswap r32/r64
                    {
                        if ( 0 != _prefix.size || 0 != _prefix.sse2_repeat )
                            unhandled();
                        _rm = ( op1 & 7 );
                        decode_rex();
                        if ( _rex.W )
                            regs[ _rm ].q = flip_endian64( regs[ _rm ].q );
                        else
                            regs[ _rm ].q = flip_endian32( regs[ _rm ].d );
                        break;
                    }
                    case 0x2b: // movntps m128, xmm1 / movntpd m128, xmm1  store packed floats or doubles with a non-temporal hint
                    {
                        decode_rm();
                        if ( 3 == _mod || 0 != _prefix.sse2_repeat )
                            unhandled();
                        set_rmx64_2( xregs[ _reg ].get64( 0 ), xregs[ _reg ].get64( 1 ) );
                        break;
                    }
                    case 0xc3: // movnti m32/m64, r32/r64  store a register with a non-temporal hint
                    {
                        decode_rm();
                        if ( 3 == _mod || 0 != _prefix.size || 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( _rex.W )
                            set_rm64( regs[ _reg ].q );
                        else
                            set_rm32( regs[ _reg ].d );
                        break;
                    }
                    case 0xd1: // psrlw xmm1, xmm2/m128   shift words right logical by the count in the low qword of xmm2/m128
                    case 0xe1: // psraw xmm1, xmm2/m128   shift words right arithmetic
                    case 0xf1: // psllw xmm1, xmm2/m128   shift words left logical
                    {
                        decode_rm();
                        if ( 0x66 != _prefix.size || 0 != _prefix.sse2_repeat )
                            unhandled();
                        vec16_t & xmm1 = xregs[ _reg ];
                        uint64_t count = get_rmx64( 0 );
                        for ( uint32_t e = 0; e < 8; e++ )
                        {
                            uint16_t val = xmm1.get16( e );
                            if ( 0xe1 == op1 )
                                val = (uint16_t) ( (int16_t) val >> ( count > 15 ? 15 : count ) );
                            else if ( count > 15 )
                                val = 0;
                            else
                                val = (uint16_t) ( ( 0xd1 == op1 ) ? ( val >> count ) : ( val << count ) );
                            xmm1.set16( e, val );
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xdc: // paddusb xmm1, xmm2/m128   add unsigned bytes with saturation
                    case 0xdd: // paddusw xmm1, xmm2/m128   add unsigned words with saturation
                    case 0xe8: // psubsb xmm1, xmm2/m128    subtract signed bytes with saturation
                    case 0xe9: // psubsw xmm1, xmm2/m128    subtract signed words with saturation
                    case 0xec: // paddsb xmm1, xmm2/m128    add signed bytes with saturation
                    case 0xed: // paddsw xmm1, xmm2/m128    add signed words with saturation
                    case 0xe0: // pavgb xmm1, xmm2/m128     average unsigned bytes, rounding up
                    case 0xe3: // pavgw xmm1, xmm2/m128     average unsigned words, rounding up
                    {
                        decode_rm();
                        if ( 0x66 != _prefix.size || 0 != _prefix.sse2_repeat )
                            unhandled();
                        vec16_t xmm1 = xregs[ _reg ];
                        vec16_t target;
                        bool words = ( 0xdd == op1 || 0xe9 == op1 || 0xed == op1 || 0xe3 == op1 );
                        if ( words )
                        {
                            for ( uint32_t e = 0; e < 8; e++ )
                            {
                                uint16_t a = xmm1.get16( e ), b = get_rmx16( e ), r;
                                if ( 0xdd == op1 )
                                    r = saturate<uint16_t>( (int32_t) a + (int32_t) b );
                                else if ( 0xe9 == op1 )
                                    r = (uint16_t) saturate<int16_t>( (int32_t) (int16_t) a - (int32_t) (int16_t) b );
                                else if ( 0xed == op1 )
                                    r = (uint16_t) saturate<int16_t>( (int32_t) (int16_t) a + (int32_t) (int16_t) b );
                                else
                                    r = (uint16_t) ( ( (uint32_t) a + (uint32_t) b + 1 ) >> 1 );
                                target.set16( e, r );
                            }
                        }
                        else
                        {
                            for ( uint32_t e = 0; e < 16; e++ )
                            {
                                uint8_t a = xmm1.get8( e ), b = get_rmx8( e ), r;
                                if ( 0xdc == op1 )
                                    r = saturate<uint8_t>( (int32_t) a + (int32_t) b );
                                else if ( 0xe8 == op1 )
                                    r = (uint8_t) saturate<int8_t>( (int32_t) (int8_t) a - (int32_t) (int8_t) b );
                                else if ( 0xec == op1 )
                                    r = (uint8_t) saturate<int8_t>( (int32_t) (int8_t) a + (int32_t) (int8_t) b );
                                else
                                    r = (uint8_t) ( ( (uint32_t) a + (uint32_t) b + 1 ) >> 1 );
                                target.set8( e, r );
                            }
                        }
                        xregs[ _reg ] = target;
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xf5: // pmaddwd xmm1, xmm2/m128   multiply signed words and add adjacent pairs of products into dwords
                    {
                        decode_rm();
                        if ( 0x66 != _prefix.size || 0 != _prefix.sse2_repeat )
                            unhandled();
                        vec16_t xmm1 = xregs[ _reg ];
                        vec16_t target;
                        for ( uint32_t e = 0; e < 4; e++ )
                        {
                            int64_t lo = (int64_t) (int16_t) xmm1.get16( 2 * e ) * (int16_t) get_rmx16( 2 * e );
                            int64_t hi = (int64_t) (int16_t) xmm1.get16( 2 * e + 1 ) * (int16_t) get_rmx16( 2 * e + 1 );
                            target.set32( e, (uint32_t) ( lo + hi ) ); // only 0x8000 * 0x8000 twice overflows; it wraps to 0x80000000
                        }
                        xregs[ _reg ] = target;
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xf7: // maskmovdqu xmm1, xmm2   store the bytes of xmm1 whose mask byte in xmm2 has its high bit set to [rdi]
                    {
                        decode_rm();
                        if ( 0x66 != _prefix.size || 0 != _prefix.sse2_repeat || 3 != _mod )
                            unhandled();
                        uint64_t address = mode32 ? ( 0x67 == _prefix.address_size ? regs[ rdi ].w : regs[ rdi ].d )
                                                  : ( 0x67 == _prefix.address_size ? regs[ rdi ].d : regs[ rdi ].q );
                        vec16_t data = xregs[ _reg ];
                        vec16_t mask = xregs[ _rm ];
                        for ( uint32_t e = 0; e < 16; e++ )
                            if ( mask.get8( e ) & 0x80 )
                                setui8( address + e, data.get8( e ) );
                        break;
                    }
                    case 0xd2:
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0x66 == _prefix.size ) // psrld xmm1, xmm2/m128   shift dwords in xmm1 right by amount specified
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            uint64_t count = get_rmx64( 0 );
                            for ( uint32_t e = 0; e < 4; e++ )
                            {
                                if ( count > 31 )
                                    xmm1.set32( e, 0 );
                                else
                                    xmm1.set32( e, xmm1.get32( e ) >> count );
                            }
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xd3:
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0x66 == _prefix.size ) // psrlq xmm1, xmm2/m128   shift qwords right while shifting in 0s
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            uint64_t count = get_rmx64( 0 );
                            if ( count > 63 )
                            {
                                xmm1.set64( 0, 0 );
                                xmm1.set64( 1, 0 );
                            }
                            else
                            {
                                xmm1.set64( 0, xmm1.get64( 0 ) >> count );
                                xmm1.set64( 1, xmm1.get64( 1 ) >> count );
                            }
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0xd4: // paddq xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            xmm1.set64( 0, xmm1.get64( 0 ) + get_rmx64( 0 ) );
                            xmm1.set64( 1, xmm1.get64( 1 ) + get_rmx64( 1 ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xd5:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // pmullw xmm1, xmm2/m128  multiply signed words and store low 16 bits of results
                        {
                            vec16_t xmm1 = xregs[ _reg ];
                            vec16_t & dst = xregs[ _reg ];

                            for ( uint32_t e = 0; e < 8; e++ )
                                dst.set16( e, (int16_t) xmm1.get16( e ) * (int16_t) get_rmx16( e ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xd6: // movq r/m64, xmm
                    {
                        decode_rm();
                        if ( 0x66 != _prefix.size )
                            unhandled();
                        else if ( 3 == _mod )
                        {
                            uint64_t val = xregs[ _reg ].get64( 0 );
                            xregs[ _rm ].set64( 0, val );
                            xregs[ _rm ].set64( 1, 0 );
                        }
                        else
                            set_rm64( xregs[ _reg ].get64( 0 ) );
                        break;
                    }
                    case 0xd7:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // pmovmskb reg, xmm
                        {
                            // move the high bits of each byte to create a mask 16 bits long in reg
                            uint32_t mask = 0;
                            for ( uint32_t b = 0; b < 16; b++ )
                                if ( xregs[ _rm ].get8( b ) & 0x80 )
                                    mask |= ( 1ull << b );
                            regs[ _reg ].q = mask;
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0xd8: // psubusb xmm1, xmm2/m128 subtract unsigned bytes and saturate result
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t xmm1 = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 16; i++ )
                                xregs[ _reg ].set8( i, subtract_and_saturate_unsigned( xmm1.get8( i ), get_rmx8( i ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xd9: // psubusw xmm1, xmm2/m128 subtract unsigned words and saturate result
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t xmm1 = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 8; i++ )
                                xregs[ _reg ].set16( i, subtract_and_saturate_unsigned( xmm1.get16( i ), get_rmx16( i ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xda: // pminub xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            for ( uint32_t x = 0; x < 16; x++ )
                                xregs[ _reg ].set8( x, get_min( xregs[ _reg ].get8( x ), get_rmx8( x ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xdb:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )  // pand xmm1, xmm2/m128
                        {
                            xregs[ _reg ].set64( 0, xregs[ _reg ].get64( 0 ) & get_rmx64( 0 ) );
                            xregs[ _reg ].set64( 1, xregs[ _reg ].get64( 1 ) & get_rmx64( 1 ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xde: // pmaxub xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            for ( uint32_t e = 0; e < 16; e++ )
                                xmm1.set8( e, get_max( xmm1.get8( e ), get_rmx8( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xdf: // pandn xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            xregs[ _reg ].set64( 0, ~( xregs[ _reg ].get64( 0 ) ) & get_rmx64( 0 ) );
                            xregs[ _reg ].set64( 1, ~( xregs[ _reg ].get64( 1 ) ) & get_rmx64( 1 ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xe2:
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // psrad xmm1, xmm2/m128   shift signed dword in xmm1 right by xmm2/m128
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            uint64_t shift = get_rmx64( 0 );
                            for ( uint32_t e = 0; e < 4; e++ )
                            {
                                if ( shift >= 32 )
                                    xmm1.set32( e, highest_bit( xmm1.get32( e ) ) ? 0xffffffff : 0 );
                                else
                                    xmm1.set32( e, ( (int32_t) xmm1.get32( e ) ) >> shift );
                            }
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xe4: // pmulhuw xmm1, xmm2/m128
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0x66 != _prefix.size )
                            unhandled();
                        decode_rm();
                        vec16_t target = xregs[ _reg ];
                        vec16_t xmm1 = xregs[ _reg ];
                        for ( uint32_t x = 0; x < 8; x++ )
                        {
                            uint32_t prod = (uint32_t) xmm1.get16( x ) * (uint32_t) get_rmx16( x );
                            target.set16( x, prod >> 16 );
                        }
                        xregs[ _reg ] = target;
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xe5: // pmulhw xmm1, xmm2/m128
                    {
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0x66 != _prefix.size )
                            unhandled();
                        decode_rm();
                        vec16_t target = xregs[ _reg ];
                        vec16_t xmm1 = xregs[ _reg ];
                        for ( uint32_t x = 0; x < 8; x++ )
                        {
                            int32_t prod = (int32_t) (int16_t) xmm1.get16( x ) * (int32_t) (int16_t) get_rmx16( x );
                            target.set16( x, prod >> 16 );
                        }
                        xregs[ _reg ] = target;
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xe6:
                    {
                        decode_rm();
                        if ( 0xf3 == _prefix.sse2_repeat ) // cvtdq2pd xmm1, xmm2/m64  convert two packed signed dword ints from xmm2/mem to 2 double fp values in xmm1
                        {
                            vec16_t xmm1 = xregs[ _reg ];
                            uint32_t val0 = get_rmx32( 0 );
                            uint32_t val1 = get_rmx32( 1 );
                            xregs[ _reg ].setd( 0, (double) (int32_t) val0 );
                            xregs[ _reg ].setd( 1, (double) (int32_t) val1 );
                        }
                        else if ( 0x66 == _prefix.size ) // cvttpd2dq xmm1, xmm2/m128  convert two doubles to two signed dword integers
                        {
                            double val0 = get_rmxdouble( 0 );
                            double val1 = get_rmxdouble( 1 );
                            xregs[ _reg ].set32( 0, sse_to_int<int32_t>( val0, ROUNDING_MODE_TRUNCATE ) );
                            xregs[ _reg ].set32( 1, sse_to_int<int32_t>( val1, ROUNDING_MODE_TRUNCATE ) );
                            xregs[ _reg ].set64( 1, 0 ); // the high qword is zeroed
                        }
                        else if ( 0xf2 == _prefix.sse2_repeat ) // cvtpd2dq xmm1, xmm2/m128  convert two doubles to two signed dwords using the mxcsr rounding mode
                        {
                            double val0 = get_rmxdouble( 0 );
                            double val1 = get_rmxdouble( 1 );
                            uint8_t rounding = get_mxcsr_rounding_mode();
                            xregs[ _reg ].set32( 0, sse_to_int<int32_t>( val0, rounding ) );
                            xregs[ _reg ].set32( 1, sse_to_int<int32_t>( val1, rounding ) );
                            xregs[ _reg ].set64( 1, 0 );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xe7:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size ) // movntdq m128, xmm1  move packed integers from xmm to mm using non-temporal hint
                        {
                            vec16_t xmm1 = xregs[ _reg ];
                            set_rmx64( 0, xmm1.get64( 0 ) );
                            set_rmx64( 1, xmm1.get64( 1 ) );
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0xea: // pminsw xmm, xmm/m128
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            for ( uint32_t e = 0; e < 8; e++ )
                                xmm1.set16( e, get_min( (int16_t) xmm1.get16( e ), (int16_t) get_rmx16( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xeb: // por xmm, xmm/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            if ( 3 == _mod )
                            {
                                xregs[ _reg ].set64( 0, xregs[ _reg ].get64( 0 ) | xregs[ _rm ].get64( 0 ) );
                                xregs[ _reg ].set64( 1, xregs[ _reg ].get64( 1 ) | xregs[ _rm ].get64( 1 ) );
                            }
                            else
                            {
                                xregs[ _reg ].set64( 0, xregs[ _reg ].get64( 0 ) | get_rmx64( 0 ) );
                                xregs[ _reg ].set64( 1, xregs[ _reg ].get64( 1 ) | get_rmx64( 1 ) );
                            }
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xee: // pmaxsw xmm, xmm/m128
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            for ( uint32_t e = 0; e < 8; e++ )
                                xmm1.set16( e, get_max( (int16_t) xmm1.get16( e ), (int16_t) get_rmx16( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xef: // pxor xmm, xmm/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            xmm1.set64( 0, xmm1.get64( 0 ) ^ get_rmx64( 0 ) );
                            xmm1.set64( 1, xmm1.get64( 1 ) ^ get_rmx64( 1 ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xf2:
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0x66 == _prefix.size ) // pslld xmm1, xmm2/m128   shift dwords left while shifting in 0s
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            uint64_t count = get_rmx64( 0 );
                            for ( uint32_t e = 0; e < 4; e++ )
                            {
                                if ( count > 31 )
                                    xmm1.set32( e, 0 );
                                else
                                    xmm1.set32( e, xmm1.get32( e ) << count );
                            }
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0xf3:
                    {
                        decode_rm();
                        if ( 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0x66 == _prefix.size ) // psllq xmm1, xmm2/m128   shift qwords left while shifting in 0s
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            uint64_t count = get_rmx64( 0 );
                            if ( count > 63 )
                            {
                                xmm1.set64( 0, 0 );
                                xmm1.set64( 1, 0 );
                            }
                            else
                            {
                                xmm1.set64( 0, xmm1.get64( 0 ) << count );
                                xmm1.set64( 1, xmm1.get64( 1 ) << count );
                            }
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0xf4: // pmuludq xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t xmm1 = xregs[ _reg ];
                            xregs[ _reg ].set64( 0, (uint64_t) xmm1.get32( 0 ) * (uint64_t) get_rmx32( 0 ) );
                            xregs[ _reg ].set64( 1, (uint64_t) xmm1.get32( 2 ) * (uint64_t) get_rmx32( 2 ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xf6: // psadbw xmm1, xmm2/m128  compute absolute differences on bytes and store results in low words of each part of result
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t xmm1 = xregs[ _reg ];
                            uint16_t sumlow = 0;
                            uint16_t sumhigh = 0;

                            for ( uint32_t i = 0; i < 8; i++ )
                            {
                                sumlow += (uint16_t) absolute_difference( xmm1.get8( i ), get_rmx8( i ) );
                                sumhigh += (uint16_t) absolute_difference( xmm1.get8( i + 8 ), get_rmx8( i + 8 ) );
                            }

                            xregs[ _reg ].zero();
                            xregs[ _reg ].set16( 0, sumlow );
                            xregs[ _reg ].set16( 4, sumhigh );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xf8: // psubb xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t xmm1 = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 16; i++ )
                                xregs[ _reg ].set8( i, xmm1.get8( i ) - get_rmx8( i ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xf9: // psubw xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            for ( uint32_t i = 0; i < 8; i++ )
                                xregs[ _reg ].set16( i, xregs[ _reg ].get16( i ) - get_rmx16( i ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xfa: // psubd xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t xmm1 = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 4; i++ )
                                xregs[ _reg ].set32( i, xmm1.get32( i ) - get_rmx32( i ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xfb: // psubq xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 2; i++ )
                                xmm1.set64( i, xmm1.get64( i ) - get_rmx64( i ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xfc: // paddb xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 16; i++ )
                                xmm1.set8( i, xmm1.get8( i ) + get_rmx8( i ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xfd: // paddw xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 8; i++ )
                                xmm1.set16( i, xmm1.get16( i ) + get_rmx16( i ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0xfe: // paddd xmm1, xmm2/m128
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )
                        {
                            vec16_t & xmm1 = xregs[ _reg ];
                            for ( uint32_t i = 0; i < 4; i++ )
                                xmm1.set32( i, xmm1.get32( i ) + get_rmx32( i ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    default:
                        unhandled();
                }
                break;
            }
            case 0x27: // daa  decimal adjust after al addition
            {
                if ( mode32 )
                {
                    uint8_t old_al = regs[ rax ].b;
                    uint8_t al_check = flag_a() ? 0x9F : 0x99;

                    if ( ( ( old_al & 0xf ) > 9 ) || flag_a() )
                    {
                        regs[ rax ].b += 6;
                        setflag_a( true );
                    }

                    if ( ( old_al > al_check ) || flag_c() )
                    {
                        regs[ rax ].b += 0x60;
                        setflag_c( true );
                    }
                    set_PSZ( regs[ rax ].b );
                }
                else
                    unhandled();
                break;
            }
            case 0x26: case 0x2e: case 0x36: case 0x3e: // es, cs, ss, and ds. their bases are 0, so these have no effect, like when they're branch hints
            {
                _prefix.rex = 0; // it only counts if it's just before the opcode
                goto _prefix_is_set; // don't wipe other prefixes that may have been set
            }
            case 0x2f: // das  decimal adjust after al subtraction
            {
                if ( mode32 )
                {
                    uint8_t old_al = regs[ rax ].b;
                    uint8_t al_check = flag_a() ? 0x9F : 0x99;

                    if ( ( ( old_al & 0xf ) > 9 ) || flag_a() )
                    {
                        regs[ rax ].b -= 6;
                        setflag_a( true );
                    }
                    else
                        setflag_a( false );

                    if ( ( old_al > al_check ) || flag_c() )
                    {
                        regs[ rax ].b -= 0x60;
                        setflag_c( true );
                    }
                    else
                        setflag_c( false );
                    set_PSZ( regs[ rax ].b );
                }
                else
                    unhandled();
                break;
            }
            case 0x37: // aaa
            {
                if ( mode32 )
                {
                    if ( ( ( regs[ rax ].b & 0xf ) > 9 ) || flag_a() )
                    {
                        regs[ rax ].w += 0x106;
                        setflag_a( true );
                        setflag_c( true );
                    }
                    else
                    {
                        setflag_a( false );
                        setflag_c( false );
                    }
                    regs[ rax ].b &= 0xf;
                }
                else
                    unhandled();
                break;
            }
            case 0x3f: // aas
            {
                if ( mode32 )
                {
                    if ( ( ( regs[ rax ].b & 0xf ) > 9 ) || flag_a() )
                    {
                        regs[ rax ].w -= 6;
                        regs[ rax ].h -= 1;
                        setflag_a( true );
                        setflag_c( true );
                    }
                    else
                    {
                        setflag_a( false );
                        setflag_c( false );
                    }
                    regs[ rax ].b &= 0xf;
                }
                else
                    unhandled();
                break;
            }
            case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: // REX prefix if x64 or inc if x32
            case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f: // REX prefix if x64 or dec if x32
            {
                if ( mode32 )
                {
                    uint8_t reg = op & 7;
                    if ( op < 0x48 ) // inc
                    {
                        if ( 0x66 == _prefix.size )
                        {
                            uint16_t val = 1 + regs[ reg ].w;
                            set_PSZ( val );
                            setflag_a( 0 == ( val & 0xf ) );
                            setflag_o( 0x8000 == val );
                            regs[ reg ].w = val;
                        }
                        else
                        {
                            uint32_t val = 1 + regs[ reg ].d;
                            set_PSZ( val );
                            setflag_a( 0 == ( val & 0xf ) );
                            setflag_o( 0x80000000 == val );
                            regs[ reg ].d = val;
                        }
                    }
                    else // dec
                    {
                        if ( 0x66 == _prefix.size )
                        {
                            uint16_t val = regs[ reg ].w - 1;
                            set_PSZ( val );
                            setflag_a( 0xf == ( val & 0xf ) );
                            setflag_o( 0x7fff == val );
                            regs[ reg ].w = val;
                        }
                        else
                        {
                            uint32_t val = regs[ reg ].d - 1;
                            set_PSZ( val );
                            setflag_a( 0xf == ( val & 0xf ) );
                            setflag_o( 0x7fffffff == val );
                            regs[ reg ].d = val;
                        }
                    }
                }
                else
                {
                    _prefix.rex = op;
                    goto _prefix_is_set;
                }
                break;
            }
            case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: // push
            {
                _rm = op & 7;
                decode_rex();
                push( regs[ _rm ].q );
                break;
            }
            case 0x58: case 0x59: case 0x5a: case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: // pop
            {
                _rm = op & 7;
                decode_rex();
                if ( stack16() )
                    regs[ _rm ].w = (uint16_t) pop();
                else
                    regs[ _rm ].q = pop();
                break;
            }
            case 0x60: // pusha/pushad (invalid in 64-bit mode)
            {
                if ( !mode32 )
                    unhandled();

                if ( 0x66 == _prefix.size )
                {
                    uint16_t original_sp = regs[ rsp ].w;
                    push( regs[ rax ].w );
                    push( regs[ rcx ].w );
                    push( regs[ rdx ].w );
                    push( regs[ rbx ].w );
                    push( original_sp );
                    push( regs[ rbp ].w );
                    push( regs[ rsi ].w );
                    push( regs[ rdi ].w );
                }
                else
                {
                    uint32_t original_sp = regs[ rsp ].d;
                    push( regs[ rax ].d );
                    push( regs[ rcx ].d );
                    push( regs[ rdx ].d );
                    push( regs[ rbx ].d );
                    push( original_sp );
                    push( regs[ rbp ].d );
                    push( regs[ rsi ].d );
                    push( regs[ rdi ].d );
                }
                break;
            }
            case 0x61: // popa/popad (invalid in 64-bit mode)
            {
                if ( !mode32 )
                    unhandled();

                if ( 0x66 == _prefix.size )
                {
                    regs[ rdi ].w = (uint16_t) pop();
                    regs[ rsi ].w = (uint16_t) pop();
                    regs[ rbp ].w = (uint16_t) pop();
                    pop(); // ignore sp
                    regs[ rbx ].w = (uint16_t) pop();
                    regs[ rdx ].w = (uint16_t) pop();
                    regs[ rcx ].w = (uint16_t) pop();
                    regs[ rax ].w = (uint16_t) pop();
                }
                else
                {
                    regs[ rdi ].d = (uint32_t) pop();
                    regs[ rsi ].d = (uint32_t) pop();
                    regs[ rbp ].d = (uint32_t) pop();
                    pop(); // ignore esp
                    regs[ rbx ].d = (uint32_t) pop();
                    regs[ rdx ].d = (uint32_t) pop();
                    regs[ rcx ].d = (uint32_t) pop();
                    regs[ rax ].d = (uint32_t) pop();
                }
                break;
            }
            case 0x63: // movsxd reg, r/m. also movsxq
            {
                decode_rm();
                if ( _rex.W )
                    regs[ _reg ].q = (int32_t) get_rm32();
                else if ( 0x66 == _prefix.size )
                    regs[ _reg ].w = get_rm16();
                else
                    regs[ _reg ].q = get_rm32();
                break;
            }
            case 0x64: case 0x65: // prefix for fs: and gs:
            {
                _prefix.segment = op;
                goto _prefix_is_set;
            }
            case 0x66: // operand-size override
            {
                _prefix.size = op;
                goto _prefix_is_set;
            }
            case 0x67: // address-size override
            {
                _prefix.address_size = op;
                goto _prefix_is_set;
            }
            case 0x68: // push imm16 / imm32
            {
                uint64_t val;
                if ( 0x66 == _prefix.size )
                    val = (int16_t) get_rip16();
                else
                    val = (int32_t) get_rip32();
                push( val );
                break;
            }
            case 0x69: // imul reg, r/m, imm
            {
                decode_rm();

                if ( _rex.W ) // 64-bit: imm32 sign-extended to 64
                {
                    int64_t imm = (int32_t) get_rip32(); // must read this prior to the get_rm64() call in case it's rip-relative
                    int64_t resultHigh = 0;
                    uint64_t resultLow = CMultiply128::mul_s64_s64( (int64_t) get_rm64(), imm, &resultHigh );
                    regs[ _reg ].q = resultLow;
                    int64_t expectedHigh = ( (int64_t) resultLow < 0 ) ? -1 : 0;
                    setflag_CO( resultHigh != expectedHigh ); // SF/ZF/AF/PF undefined
                }
                else if ( 0x66 == _prefix.size ) // 16-bit: imm16
                {
                    int32_t imm = (int16_t) get_rip16();
                    int32_t result32 = (int32_t) (int16_t) get_rm16() * imm;
                    uint16_t result16 = (uint16_t) result32;
                    regs[ _reg ].q = ( regs[ _reg ].q & ~ (uint64_t) 0xffff ) | result16;
                    setflag_CO( result32 != (int32_t) (int16_t) result16 ); // SF/ZF/AF/PF undefined
                }
                else // 32-bit: imm32
                {
                    int64_t imm = (int32_t) get_rip32();
                    int64_t result64 = (int64_t) (int32_t) get_rm32() * imm;
                    uint32_t result32 = (uint32_t) result64;
                    regs[ _reg ].q = result32;
                    setflag_CO( result64 != (int64_t) (int32_t) result32 ); // SF/ZF/AF/PF undefined
                }
                break;
            }
            case 0x6a: // push imm8. sign-extended to 64 bits
            {
                push( (int64_t) (int8_t) get_rip8() );
                break;
            }
            case 0x6b: // imul reg, r/m, se(imm8). 16, 32, and 64-bit values
            {
                decode_rm();
                int8_t imm8 = get_rip8();

                if ( _rex.W ) // 64-bit
                {
                    int64_t resultHigh = 0;
                    uint64_t resultLow = CMultiply128::mul_s64_s64( (int64_t) get_rm64(), (int64_t) imm8, &resultHigh );
                    regs[ _reg ].q = resultLow;
                    int64_t expectedHigh = ( (int64_t) resultLow < 0 ) ? -1 : 0;
                    setflag_CO( resultHigh != expectedHigh ); // SF/ZF/AF/PF undefined
                }
                else if ( 0x66 == _prefix.size ) // 16-bit
                {
                    int32_t result32 = (int32_t) (int16_t) get_rm16() * (int32_t) imm8;
                    uint16_t result16 = (uint16_t) result32;
                    regs[ _reg ].q = ( regs[ _reg ].q & ~ (uint64_t) 0xffff ) | result16;
                    setflag_CO( result32 != (int32_t) (int16_t) result16 ); // SF/ZF/AF/PF undefined
                }
                else // 32-bit
                {
                    int64_t result64 = (int64_t) (int32_t) get_rm32() * (int64_t) imm8;
                    uint32_t result32 = (uint32_t) result64;
                    regs[ _reg ].q = result32;
                    setflag_CO( result64 != (int64_t) (int32_t) result32 ); // SF/ZF/AF/PF undefined
                }
                break;
            }
            case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77: // jcc
            case 0x78: case 0x79: case 0x7a: case 0x7b: case 0x7c: case 0x7d: case 0x7e: case 0x7f:
            {
                int16_t offset = (int8_t) get_rip8();
                if ( check_condition( op & 0xf ) )
                    rip += offset;
                break;
            }
            case 0x80: // math r/m8, i8
            {
                decode_rm();
                uint8_t value = get_rip8(); // must read this prior to the get_rm_ptr8() call in case it's rip-relative
                do_math( _reg, get_rm_ptr8(), value );
                break;
            }
            case 0x81: // math r/m, imm32
            {
                decode_rm();
                uint8_t math = _reg;
                if ( _rex.W )
                {
                    int32_t r = get_rip32();
                    uint64_t val = get_rm64();
                    do_math( math, &val, (uint64_t) r );
                    if ( 7 != math )
                        set_rm64( val );
                }
                else if ( 0x66 == _prefix.size )
                {
                    uint16_t r = get_rip16();
                    uint16_t val = get_rm16();
                    do_math( math, &val, r );
                    if ( 7 != math )
                        set_rm16( val );
                }
                else
                {
                    uint32_t r = get_rip32();
                    uint32_t val = get_rm32();
                    do_math( math, &val, r );
                    if ( 7 != math )
                        set_rm32( val );
                }
                break;
            }
            case 0x83: // math sign_extend( imm8 )
            {
                decode_rm();
                int8_t imm8 = (int8_t) get_rip8();
                uint8_t math = _reg;

                if ( _rex.W ) // if wide/64-bit
                {
                    uint64_t val = get_rm64();
                    do_math( math, &val, (uint64_t) imm8 );
                    if ( 7 != math )
                        set_rm64( val );
                }
                else if ( 0x66 == _prefix.size )
                {
                    uint16_t val = get_rm16();
                    do_math( math, &val, (uint16_t) imm8 );
                    if ( 7 != math )
                        set_rm16( val );
                }
                else
                {
                    uint32_t val = get_rm32();
                    do_math( math, &val, (uint32_t) imm8 );
                    if ( 7 != math )
                        set_rm32( val );
                }
                break;
            }
            case 0x84: // test r/m8, r8
            {
                decode_rm();
                op_and( get_rm8(), get_reg8() );
                break;
            }
            case 0x85: // test r/m, reg
            {
                decode_rm();
                if ( _rex.W )
                    op_and( get_rm64(), regs[ _reg ].q );
                else if ( 0x66 == _prefix.size )
                    op_and( get_rm16(), regs[ _reg ].w );
                else
                    op_and( get_rm32(), regs[ _reg ].d );
                break;
            }
            case 0x86: // xchg r/m8, r8
            {
                decode_rm();
                uint8_t tmp = get_reg8();
                set_reg8( get_rm8() );
                set_rm8( tmp );
                break;
            }
            case 0x87: // xchg r/m, reg  16, 32, 64
            {
                decode_rm();
                if ( _rex.W )
                {
                    uint64_t tmp = regs[ _reg ].q;
                    regs[ _reg ].q = get_rm64();
                    set_rm64( tmp );
                }
                else if ( 0x66 == _prefix.size )
                {
                    uint16_t tmp = regs[ _reg ].w;
                    regs[ _reg ].w = get_rm16();
                    set_rm16( tmp );
                }
                else
                {
                    uint32_t tmp = regs[ _reg ].d;
                    regs[ _reg ].q = get_rm32();
                    set_rm32( tmp );
                }
                break;
            }
            case 0x88: // mov r/m8, r8
            {
                decode_rm();
                set_rm8( get_reg8() );
                break;
            }
            case 0x89: // mov r/m, reg
            {
                decode_rm();
                if ( _rex.W )
                    set_rm64( regs[ _reg ].q );
                else if ( 0x66 == _prefix.size )
                    set_rm16( regs[ _reg ].w );
                else
                    set_rm32( regs[ _reg ].d );
                break;
            }
            case 0x8a: // mov r8, r/m8
            {
                decode_rm();
                set_reg8( get_rm8() );
                break;
            }
            case 0x8b: // mov reg, r/m
            {
                decode_rm();
                if ( _rex.W )
                    regs[ _reg ].q = get_rm64();
                else if ( 0x66 == _prefix.size )
                    regs[ _reg ].w = get_rm16();
                else
                    regs[ _reg ].q = get_rm32();
                break;
            }
            case 0x8c: // mov r/m 16 or 64, Sreg (but only moves 16 bits)
            {
                decode_rm();
                uint16_t val = 0;
                if ( _reg > 5 )
                    unhandled();
                val = sregs[ _reg ].w;

                if ( _mod < 3 || ( 0x66 == _prefix.size && !_rex.W ) ) // always 16 bits in memory
                    set_rm16( val );
                else
                    regs[ _rm ].q = val;
                break;
            }
            case 0x8d: // lea
            {
                decode_rm();
                if ( _rex.W )
                    regs[ _reg ].q = effective_address();
                else if ( 0x66 == _prefix.size )
                    regs[ _reg ].w = (uint16_t) effective_address();
                else
                    regs[ _reg ].q = 0xffffffff & effective_address();
                break;
            }
            case 0x8e: // mov Sreg, r/m 16 or 64 (but only moves 16 bits)
            {
                decode_rm();
                uint16_t val = 0xffff & get_rm();
                if ( 1 == _reg || _reg > 5 )
                    unhandled();
                if ( 5 != _reg )
                    sregs[ _reg ].w = val;
                break;
            }
            case 0x8f:
            {
                decode_rm();
                if ( 0 == _reg )
                {
                    if ( stack16() )
                        set_rm16( (uint16_t) pop() );
                    else if ( mode32 )
                        set_rm32( (uint32_t) pop() );
                    else
                        set_rm64( pop() );
                }
                else
                    unhandled(); // AMD XOP prefix
                break;
            }
            case 0x90: // nop (and pause with f3), unless REX.B makes it xchg r8, rax
                if ( 0 == ( _prefix.rex & 1 ) )
                    break;
                // fall through
            case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: // xchg ax, r  (widths 16, 32, 64)
            {
                _rm = op & 0xf;
                if ( 0 != _prefix.rex )
                {
                    decode_rex();
                    if ( _rex.W )
                        do_swap( regs[ rax ].q, regs[ _rm ].q ); // can use swap here because the full q is updated
                    else if ( 0x66 == _prefix.size )
                    {
                        uint16_t tmp = regs[ rax ].w;
                        regs[ rax ].w = regs[ _rm ].w;
                        regs[ _rm ].w = tmp;
                    }
                    else
                    {
                        uint32_t tmp = regs[ rax ].d;
                        regs[ rax ].q = regs[ _rm ].d;
                        regs[ _rm ].q = tmp;
                    }
                }
                else if ( 0x66 == _prefix.size )
                {
                    uint16_t tmp = regs[ rax ].w;
                    regs[ rax ].w = regs[ _rm ].w;
                    regs[ _rm ].w = tmp;
                }
                else
                {
                    uint32_t tmp = regs[ rax ].d;
                    regs[ rax ].q = regs[ _rm ].d;
                    regs[ _rm ].q = tmp;
                }
                break;
            }
            case 0x98: // cbw/cwde/cdqe
            {
                decode_rex();
                if ( _rex.W )
                    regs[ rax ].q = (int32_t) regs[ rax ].d;
                else if ( 0x66 == _prefix.size )
                    regs[ rax ].w = (uint16_t) (int16_t) (int8_t) regs[ rax ].b;
                else
                    regs[ rax ].q = (uint32_t) (int16_t) regs[ rax ].w;
                break;
            }
            case 0x99: // cwd/cdq/cqo
            {
                decode_rex();
                if ( _rex.W )
                    regs[ rdx ].q = ( highest_bit( regs[ rax ].q ) ) ? ~0 : 0;
                else if ( 0x66 == _prefix.size )
                    regs[ rdx ].w = ( highest_bit( regs[ rax ].w ) ) ? 0xffff : 0;
                else
                    regs[ rdx ].q = ( highest_bit( regs[ rax ].d ) ) ? 0xffffffff : 0;
                break;
            }
            case 0x9b: // fwait. don't do anything
            {
                break;
            }
            case 0x9c: // pushf
            {
                push( ( rflags & 0x3cffff ) | 2 ); // VM and RF are always stored as 0. bit 1 is always 1
                break;
            }
            case 0x9d: // popf
            {
                const uint64_t mask = stack16() ? 0x4dd5 : 0x244dd5; // ID, AC, NT, O, D, T, S, Z, A, P, C. apps can't change the others
                rflags = ( rflags & ~mask ) | ( pop() & mask );
                break;
            }
            case 0x9e: // sahf
            {
                uint8_t h = regs[ rax ].h;
                setflag_c( 0 != ( h & ( 1 << 0 ) ) );
                setflag_p( 0 != ( h & ( 1 << 2 ) ) );
                setflag_a( 0 != ( h & ( 1 << 4 ) ) );
                setflag_z( 0 != ( h & ( 1 << 6 ) ) );
                setflag_s( 0 != ( h & ( 1 << 7 ) ) );
                break;
            }
            case 0x9f: // lahf
            {
                regs[ rax ].h = (uint8_t) ( ( flag_s() ? 0x80 : 0 ) |
                                            ( flag_z() ? 0x40 : 0 ) |
                                            ( flag_a() ? 0x10 : 0 ) |
                                            ( flag_p() ? 0x04 : 0 ) |
                                            0x02 |
                                            ( flag_c() ? 0x01 : 0 ) );
                break;
            }
            case 0xa0: // mov al, moffs8
            case 0xa1: // mov ax, moffs16 (also 32 and 64 bit)
            {
                uint64_t segment_offset = ( 0x64 == _prefix.segment ) ? sregs[ rfs ].q : ( 0x65 == _prefix.segment ) ? sregs[ rgs ].q : 0;
                decode_rex();
                uint64_t addr = mode32 ? lower32_address( segment_offset + get_rip32() ) : segment_offset + get_rip64();
                if ( 0xa0 == op )
                    regs[ rax ].b = getui8( addr );
                else if ( _rex.W )
                    regs[ rax ].q = getui64( addr );
                else if ( 0x66 == _prefix.size )
                    regs[ rax ].w = getui16( addr );
                else
                    regs[ rax ].q = getui32( addr );
                break;
            }
            case 0xa2: // mov moffs8, al
            case 0xa3: // mov moffs16, ax (also 32 and 64 bit)
            {
                uint64_t segment_offset = ( 0x64 == _prefix.segment ) ? sregs[ rfs ].q : ( 0x65 == _prefix.segment ) ? sregs[ rgs ].q : 0;
                decode_rex();
                uint64_t addr = mode32 ? lower32_address( segment_offset + get_rip32() ) : segment_offset + get_rip64();
                if ( 0xa2 == op )
                    setui8( addr, regs[ rax ].b );
                else if ( _rex.W )
                    setui64( addr, regs[ rax ].q );
                else if ( 0x66 == _prefix.size )
                    setui16( addr, regs[ rax ].w );
                else
                    setui32( addr, regs[ rax ].d );
                break;
            }
            case 0xa4: // movsb m, m  RSI to RDI
            case 0xa5: // movs m, m  RSI to RDI 16/32/64
            {
                decode_rex();
                uint8_t width = ( 0xa4 == op ) ? 1 : _rex.W ? 8 : ( 0x66 == _prefix.size ) ? 2 : 4;

                if ( 0 != _prefix.sse2_repeat ) // f3 is legal. alllow f2
                {
                    assert( ( 0xf2 == _prefix.sse2_repeat ) || ( 0xf3 == _prefix.sse2_repeat ) );
                    rep_start( true, true );
                    while ( 0 != rep_count() )
                    {
                        op_movs( width );
                        rep_decrement();
                    }
                }
                else
                    op_movs( width );
                break;
            }
            case 0xa6: // cmpsb
            case 0xa7: // cmpsw/cmpsd/cmpsq
            {
                decode_rex();
                uint8_t width = ( 0xa6 == op ) ? 1 : _rex.W ? 8 : ( 0x66 == _prefix.size ) ? 2 : 4;
                if ( 0 != _prefix.sse2_repeat )
                {
                    assert( ( 0xf2 == _prefix.sse2_repeat ) || ( 0xf3 == _prefix.sse2_repeat ) );
                    rep_start( true, true );
                    while ( 0 != rep_count() )
                    {
                        op_cmps( width );
                        rep_decrement();
                        if ( (  flag_z() && ( 0xf2 == _prefix.sse2_repeat ) ) ||
                             ( !flag_z() && ( 0xf3 == _prefix.sse2_repeat ) ) )
                            break;
                    }
                }
                else
                    op_cmps( width );
                break;
            }
            case 0xa8: // test al, imm8
            {
                op_and( regs[ rax ].b, get_rip8() );
                break;
            }
            case 0xa9: // test ax, imm16    text eax, imm32   test rax, se(imm32)
            {
                decode_rex();
                if ( _rex.W )
                    op_and( regs[ rax ].q, (uint64_t) (int32_t) get_rip32() );
                else if ( 0x66 == _prefix.size )
                    op_and( regs[ rax ].w, get_rip16() );
                else
                    op_and( regs[ rax ].d, get_rip32() );
                break;
            }
            case 0xaa: // stosb
            case 0xab: // stos
            {
                decode_rex();
                uint8_t width = ( 0xaa == op ) ? 1 : _rex.W ? 8: ( 0x66 == _prefix.size ) ? 2 : 4;

                if ( 0 != _prefix.sse2_repeat ) // f3 is legal. alllow f2
                {
                    assert( ( 0xf2 == _prefix.sse2_repeat ) || ( 0xf3 == _prefix.sse2_repeat ) );
                    rep_start( false, true );
                    while ( 0 != rep_count() )
                    {
                        op_stos( width );
                        rep_decrement();
                    }
                }
                else
                    op_stos( width );
                break;
            }
            case 0xac: // lodsb
            case 0xad: // lodsw/lodsd/lodsq
            {
                decode_rex();
                uint8_t width = ( 0xac == op ) ? 1 : _rex.W ? 8: ( 0x66 == _prefix.size ) ? 2 : 4;

                if ( 0 != _prefix.sse2_repeat )
                {
                    assert( ( 0xf2 == _prefix.sse2_repeat ) || ( 0xf3 == _prefix.sse2_repeat ) );
                    rep_start( true, false );
                    while ( 0 != rep_count() )
                    {
                        op_lods( width );
                        rep_decrement();
                    }
                }
                else
                    op_lods( width );
                break;
            }
            case 0xae: // scasb  compare al with byte at edi/rdi then set status flags
            case 0xaf: // scasw/scasd/scasq. compare a with bytes at edi/rdi then set status flags
            {
                decode_rex();
                uint8_t width = ( 0xae == op ) ? 1 : _rex.W ? 8 : ( 0x66 == _prefix.size ) ? 2 : 4;
                if ( 0 != _prefix.sse2_repeat )
                {
                    assert( ( 0xf2 == _prefix.sse2_repeat ) || ( 0xf3 == _prefix.sse2_repeat ) );
                    rep_start( false, true );
                    while ( 0 != rep_count() )
                    {
                        op_scas( width );

                        rep_decrement();

                        if ( (  flag_z() && ( 0xf2 == _prefix.sse2_repeat ) ) ||
                             ( !flag_z() && ( 0xf3 == _prefix.sse2_repeat ) ) )
                            break;
                    }
                }
                else
                    op_scas( width );
                break;
            }
            case 0xb0: case 0xb1: case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7: // mov r8, imm8
            {
                _rm = ( op & 7 );     // the REX B (rm) bit is used to access high regs, not the REX R (reg) bit.
                _mod = 3;
                decode_rex();
                set_rm8( get_rip8() ); // no sign or zero extension; just the one byte is updated
                break;
            }
            case 0xb8: case 0xb9 : case 0xba : case 0xbb : case 0xbc : case 0xbd : case 0xbe : case 0xbf: // mov reg, immediate
            {
                _rm = ( op & 7 );
                decode_rex();
                if ( _rex.W )
                    regs[ _rm ].q = get_rip64();
                else if ( 0x66 == _prefix.size )
                    regs[ _rm ].w = get_rip16();
                else
                    regs[ _rm ].q = get_rip32();
                break;
            }
            case 0xc0: // shift r8/m8, imm8
            {
                decode_rm();
                uint8_t shift = get_rip8() & 0x1f;
                op_shift( get_rm_ptr8(), _reg, shift );
                break;
            }
            case 0xc1: // sal/shr/sar r/m, imm8
            {
                decode_rm();
                uint8_t shift = get_rip8();

                if ( _rex.W )
                {
                    shift &= 0x3f;
                    uint64_t val = get_rm64();
                    op_shift( &val, _reg, shift );
                    set_rm64( val );
                }
                else if ( 0x66 == _prefix.size )
                {
                    shift &= 0x1f;
                    uint16_t val = get_rm16();
                    op_shift( &val, _reg, shift );
                    set_rm16( val );
                }
                else
                {
                    shift &= 0x1f;
                    uint32_t val = get_rm32();
                    op_shift( &val, _reg, shift );
                    set_rm32( val );
                }
                break;
            }
            case 0xc2: // ret imm16
            {
                uint16_t imm16 = get_rip16();
                near_branch();
                rip = pop();
                regs[ rsp ].q += imm16;
                break;
            }
            case 0xc3: // ret
            {
                near_branch();
                rip = pop();
                break;
            }
            case 0xc4: // three-byte VEX scalar integer instructions
            {
                if ( 0 != _prefix.size || 0 != _prefix.sse2_repeat || 0 != _prefix.rex )
                    unhandled();

                uint8_t vex2 = get_rip8();
                uint8_t vex3 = get_rip8();
                uint8_t map = vex2 & 0x1f;
                uint8_t vreg = (uint8_t) ( ( ~vex3 >> 3 ) & 0xf );
                bool wide = ( 0 != ( vex3 & 0x80 ) );
                if ( mode32 && wide ) unhandled();
                uint8_t pp = vex3 & 3;
                uint8_t length = ( vex3 >> 2 ) & 1;
                if ( 0 != length )
                    unhandled();

                _prefix.rex = 0x40;
                if ( 0 == ( vex2 & 0x80 ) )
                    _prefix.rex |= 4;
                if ( 0 == ( vex2 & 0x40 ) )
                    _prefix.rex |= 2;
                if ( 0 == ( vex2 & 0x20 ) )
                    _prefix.rex |= 1;
                if ( wide )
                    _prefix.rex |= 8;

                uint8_t opcode = get_rip8();
                decode_rm();

                if ( 2 == map && 1 == pp && opcode >= 0xe0 && opcode <= 0xef ) // CMPccXADD
                {
                    if ( mode32 || 3 == _mod )
                        unhandled();
                    uint8_t condition = opcode & 0xf;
                    if ( wide )
                    {
                        uint64_t original = get_rm64();
                        uint64_t compare = original;
                        do_math( 7, &compare, regs[ _reg ].q );
                        if ( check_condition( condition ) ) set_rm64( original + regs[ vreg ].q );
                        regs[ _reg ].q = original;
                    }
                    else
                    {
                        uint32_t original = get_rm32();
                        uint32_t compare = original;
                        do_math( 7, &compare, regs[ _reg ].d );
                        if ( check_condition( condition ) ) set_rm32( original + regs[ vreg ].d );
                        regs[ _reg ].q = original;
                    }
                }
                else if ( 2 == map && 0 == pp && 0xf2 == opcode ) // ANDN
                {
                    if ( wide )
                    {
                        uint64_t result = ~regs[ vreg ].q & get_rm64();
                        regs[ _reg ].q = result;
                        setflag_s( 0 != ( result >> 63 ) ); setflag_z( 0 == result );
                    }
                    else
                    {
                        uint32_t result = ~regs[ vreg ].d & get_rm32();
                        regs[ _reg ].q = result;
                        setflag_s( 0 != ( result >> 31 ) ); setflag_z( 0 == result );
                    }
                    setflag_c( false ); setflag_o( false );
                }
                else if ( 2 == map && 0 == pp && 0xf7 == opcode ) // BEXTR
                {
                    uint64_t control = wide ? regs[ vreg ].q : regs[ vreg ].d;
                    uint32_t start_bit = (uint8_t) control;
                    uint32_t length_bits = (uint8_t) ( control >> 8 );
                    uint32_t bits = wide ? 64 : 32;
                    uint64_t source = wide ? get_rm64() : get_rm32();
                    uint64_t result = 0;
                    if ( start_bit < bits && length_bits != 0 )
                    {
                        uint32_t available = bits - start_bit;
                        if ( length_bits > available )
                            length_bits = available;
                        result = source >> start_bit;
                        if ( length_bits < 64 )
                            result &= ( ( 1ULL << length_bits ) - 1 );
                    }
                    if ( wide )
                        regs[ _reg ].q = result;
                    else
                        regs[ _reg ].q = (uint32_t) result;
                    setflag_z( 0 == result ); setflag_c( false ); setflag_o( false );
                }
                else if ( 2 == map && 0 == pp && 0xf3 == opcode && _reg >= 1 && _reg <= 3 ) // BLSR/BLSMSK/BLSI
                {
                    uint64_t source = wide ? get_rm64() : get_rm32();
                    uint64_t mask = wide ? ~0ULL : 0xffffffffULL;
                    uint64_t result;
                    if ( 1 == _reg )
                        result = source & ( source - 1 );
                    else if ( 2 == _reg )
                        result = source ^ ( source - 1 );
                    else
                        result = source & ( 0 - source );
                    result &= mask;
                    if ( wide )
                        regs[ vreg ].q = result;
                    else
                        regs[ vreg ].q = (uint32_t) result;
                    if ( 1 == _reg )
                        setflag_c( 0 == source );
                    else if ( 2 == _reg )
                        setflag_c( 0 == source );
                    else
                        setflag_c( 0 != source );
                    setflag_z( 0 == result );
                    setflag_s( wide ? ( 0 != ( result >> 63 ) ) : ( 0 != ( result & 0x80000000ULL ) ) );
                    setflag_o( false );
                }
                else if ( 2 == map && 0 == pp && 0xf5 == opcode ) // BZHI
                {
                    uint32_t index = regs[ vreg ].b;
                    uint32_t bits = wide ? 64 : 32;
                    uint64_t source = wide ? get_rm64() : get_rm32();
                    uint64_t result = source;
                    bool out_of_range = index >= bits;
                    if ( !out_of_range )
                        result &= index ? ( ( 1ULL << index ) - 1 ) : 0;
                    if ( wide )
                        regs[ _reg ].q = result;
                    else
                        regs[ _reg ].q = (uint32_t) result;
                    setflag_c( out_of_range ); setflag_z( 0 == result );
                    setflag_s( wide ? ( 0 != ( result >> 63 ) ) : ( 0 != ( result & 0x80000000ULL ) ) );
                    setflag_o( false );
                }
                else if ( 2 == map && ( 2 == pp || 3 == pp ) && 0xf5 == opcode ) // PDEP/PEXT
                {
                    uint64_t source = wide ? regs[ vreg ].q : regs[ vreg ].d;
                    uint64_t mask = wide ? get_rm64() : get_rm32();
                    uint64_t result = 0;
                    if ( 2 == pp ) // PEXT
                    {
                        uint64_t output_bit = 1;
                        for ( uint64_t bit = 1; bit && bit <= mask; bit <<= 1 )
                        {
                            if ( mask & bit )
                            {
                                if ( source & bit )
                                    result |= output_bit;
                                output_bit <<= 1;
                            }
                        }
                    }
                    else // PDEP
                    {
                        uint64_t input_bit = 1;
                        for ( uint64_t bit = 1; bit && bit <= mask; bit <<= 1 )
                        {
                            if ( mask & bit )
                            {
                                if ( source & input_bit )
                                    result |= bit;
                                input_bit <<= 1;
                            }
                        }
                    }
                    if ( wide )
                        regs[ _reg ].q = result;
                    else
                        regs[ _reg ].q = (uint32_t) result;
                }
                else if ( 2 == map && 3 == pp && 0xf6 == opcode ) // MULX
                {
                    uint64_t source = wide ? get_rm64() : get_rm32();
                    if ( wide )
                    {
                        uint64_t high, low;
                        CMultiply128::mul_u64_u64( &high, &low, regs[ rdx ].q, source );
                        regs[ _reg ].q = high;
                        regs[ vreg ].q = low;
                    }
                    else
                    {
                        uint64_t product = (uint64_t) regs[ rdx ].d * (uint32_t) source;
                        regs[ _reg ].q = (uint32_t) ( product >> 32 );
                        regs[ vreg ].q = (uint32_t) product;
                    }
                }
                else if ( 2 == map && 0xf7 == opcode && ( 1 == pp || 2 == pp || 3 == pp ) ) // SHLX/SHRX/SARX
                {
                    uint32_t count = regs[ vreg ].b & ( wide ? 63 : 31 );
                    if ( wide )
                    {
                        uint64_t source = get_rm64();
                        if ( 1 == pp )
                            regs[ _reg ].q = source << count;
                        else if ( 3 == pp )
                            regs[ _reg ].q = source >> count;
                        else
                            regs[ _reg ].q = (uint64_t) ( (int64_t) source >> count );
                    }
                    else
                    {
                        uint32_t source = get_rm32();
                        uint32_t result = ( 1 == pp ) ? ( source << count ) :
                                          ( 3 == pp ) ? ( source >> count ) :
                                                        (uint32_t) ( (int32_t) source >> count );
                        regs[ _reg ].q = result;
                    }
                }
                else if ( 3 == map && 3 == pp && 0xf0 == opcode ) // RORX imm8
                {
                    uint32_t count = get_rip8() & ( wide ? 63 : 31 );
                    if ( wide )
                    {
                        uint64_t source = get_rm64();
                        regs[ _reg ].q = count ? ( ( source >> count ) | ( source << ( 64 - count ) ) ) : source;
                    }
                    else
                    {
                        uint32_t source = get_rm32();
                        regs[ _reg ].q = count ? ( ( source >> count ) | ( source << ( 32 - count ) ) ) : source;
                    }
                }
                else
                    unhandled();
                break;
            }
            case 0xc6:
            {
                decode_rm();
                if ( 0 == _reg ) // mov r/m8, imm8
                    set_rm8( get_rip8() );
                else
                    unhandled();
                break;
            }
            case 0xc7: // mov r/m, imm 32-bit zero-extended immediate value
            {
                decode_rm();
                if ( _rex.W )
                    set_rm64( (int32_t) get_rip32() ); // sign-extend in the 64-bit case
                else if ( 0x66 == _prefix.size )
                    set_rm16( get_rip16() );
                else
                    set_rm32( get_rip32() );
                break;
            }
            case 0xc8: // enter alloc_size, nesting_level
            {
                uint16_t alloc_size = get_rip16();
                uint8_t nesting_level = get_rip8() % 32;

                if ( 0x66 == _prefix.size )
                    unhandled(); // I haven't found apps that use 16-bit stack elements yet. implement when it happens

                push( regs[ rbp ].q );
                uint64_t frame_temp = regs[ rsp ].q;

                if ( nesting_level > 0 )
                {
                    for ( uint8_t i = 1; i < nesting_level; i++ )
                    {
                        if ( mode32 )
                        {
                            regs[ rbp ].q -= 4;
                            push( getui32( regs[ rbp ].q ) );
                        }
                        else
                        {
                            regs[ rbp ].q -= 8;
                            push( getui64( regs[ rbp ].q ) );
                        }
                    }

                    push( frame_temp );
                }

                regs[ rbp ].q = frame_temp;
                regs[ rsp ].q -= alloc_size;
                break;
            }
            case 0xc9: // leave
            {
                regs[ rsp ].q = regs[ rbp ].q; // works for mode32 as well
                regs[ rbp ].q = pop();
                break;
            }
            case 0xcd: // int imm8  (used by 32-bit machines to make linux syscalls)
            {
                uint8_t i = get_rip8();
                if ( 0x80 == i ) // 32-bit linux syscall
                    emulator_invoke_svc( *this );
                else
                    unhandled();
                break;
            }
            case 0xd0: // shift r/m8, 1
            {
                decode_rm();
                op_shift( get_rm_ptr8(), _reg, 1 );
                break;
            }
            case 0xd1: // shift r/m (, 1) 16/32/64
            {
                decode_rm();
                if ( _rex.W )
                {
                    uint64_t val = get_rm64();
                    op_shift( &val, _reg, 1 );
                    set_rm64( val );
                }
                else if ( 0x66 == _prefix.size )
                {
                    uint16_t val = get_rm16();
                    op_shift( &val, _reg, 1 );
                    set_rm16( val );
                }
                else
                {
                    uint32_t val = get_rm32();
                    op_shift( &val, _reg, 1 );
                    set_rm32( val );
                }
                break;
            }
            case 0xd2: // shift r/m8, cl
            {
                decode_rm();
                uint8_t shift = regs[ rcx ].b;
                if ( 0 == shift )
                    break;
                shift &= 0x1f;
                uint8_t val = get_rm8();
                op_shift( &val, _reg, shift );
                set_rm8( val );
                break;
            }
            case 0xd3: // shift r/m, cl   16/32/64
            {
                decode_rm();
                uint8_t shift = regs[ rcx ].b;
                if ( 0 == shift )
                {
                    // Flags and the value are unchanged, but a 32-bit register destination is zero-extended.
                    if ( !_rex.W && 0x66 != _prefix.size && 3 == _mod )
                        regs[ _rm ].q = regs[ _rm ].d;
                    break;
                }
                if ( _rex.W )
                {
                    shift &= 0x3f;
                    uint64_t val = get_rm64();
                    op_shift( &val, _reg, shift );
                    set_rm64( val );
                }
                else if ( 0x66 == _prefix.size )
                {
                    shift &= 0x1f;
                    uint16_t val = get_rm16();
                    op_shift( &val, _reg, shift );
                    set_rm16( val );
                }
                else
                {
                    shift &= 0x1f;
                    uint32_t val = get_rm32();
                    op_shift( &val, _reg, shift );
                    set_rm32( val );
                }
                break;
            }
            case 0xd4: // aam immb
            {
                if ( mode32 )
                {
                    uint8_t imm8 = get_rip8();
                    uint8_t tmp = regs[ rax ].b;
                    regs[ rax ].h = tmp / imm8;
                    regs[ rax ].b = tmp % imm8;
                    set_PSZ( regs[ rax ].b );
                }
                else
                    unhandled();
                break;
            }
            case 0xd5: // aad immb
            {
                if ( mode32 )
                {
                    uint8_t imm8 = get_rip8();
                    uint8_t tal = regs[ rax ].b;
                    uint8_t tah = regs[ rax ].h;
                    regs[ rax ].b = ( tal + ( tah * imm8 ) ) & 0xff;
                    regs[ rax ].h = 0;
                    set_PSZ( regs[ rax ].b );
                }
                else
                    unhandled();
                break;
            }
            case 0xd7: // xlatb  set al to memory byte [ds:(e/r)bx + unsigned al]
            {
                regs[ rax ].b = getui8( regs[ rax ].b + ( mode32 ? regs[ rbx ].d : regs[ rbx ].q ) );
                break;
            }
            case 0xd8:
            {
                uint8_t op1 = get_rip8();
                uint8_t offset = op1 & 7;
                if ( op1 >= 0xc0 && op1 <= 0xc7 ) // fadd st(0), st(i)
                    poke_fp( 0, do_f80_add( peek_fp( 0 ), peek_fp( offset ) ) );
                else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fmul st(0), st(i)
                    poke_fp( 0, do_f80_mul( peek_fp( 0 ), peek_fp( offset ) ) );
                else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fcom st(0), st(i)
                    set_x87_status_compare( x87_compare( peek_fp( 0 ), peek_fp( offset ), true ) );
                else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fcomp st(0), st(i)
                {
                    set_x87_status_compare( x87_compare( peek_fp( 0 ), peek_fp( offset ), true ) );
                    pop_fp();
                }
                else if ( op1 >= 0xe0 && op1 <= 0xe7 ) // fsub st(0), st(i)
                    poke_fp( 0, do_f80_sub( peek_fp( 0 ), peek_fp( offset ) ) );
                else if ( op1 >= 0xe8 && op1 <= 0xef ) // fsubr st(0), st(i)
                    poke_fp( 0, do_f80_sub( peek_fp( offset ), peek_fp( 0 ) ) );
                else if ( op1 >= 0xf0 && op1 <= 0xf7 ) // fdiv st(0), st(i)
                    poke_fp( 0, do_f80_div( peek_fp( 0 ), peek_fp( offset ) ) );
                else if ( op1 >= 0xf8 && op1 <= 0xff ) // fdivr st(0), st(i)
                    poke_fp( 0, do_f80_div( peek_fp( offset ), peek_fp( 0 ) ) );
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fadd m32fp
                        poke_fp( 0, do_f80_add( peek_fp( 0 ), x87_operand_m32( get_rm32() ) ) );
                    else if ( 1 == _reg ) // fmul m32fp
                        poke_fp( 0, do_f80_mul( peek_fp( 0 ), x87_operand_m32( get_rm32() ) ) );
                    else if ( 2 == _reg ) // fcom m32fp
                        set_x87_status_compare( x87_compare( peek_fp( 0 ), f80_from_f( get_rmfloat() ), true ) );
                    else if ( 3 == _reg ) // fcomp m32fp
                        set_x87_status_compare( x87_compare( pop_fp(), f80_from_f( get_rmfloat() ), true ) );
                    else if ( 4 == _reg ) // fsub m32fp
                        poke_fp( 0, do_f80_sub( peek_fp( 0 ), x87_operand_m32( get_rm32() ) ) );
                    else if ( 5 == _reg ) // fsubr m32fp
                        poke_fp( 0, do_f80_sub( x87_operand_m32( get_rm32() ), peek_fp( 0 ) ) );
                    else if ( 6 == _reg ) // fdiv m32fp
                        poke_fp( 0, do_f80_div( peek_fp( 0 ), x87_operand_m32( get_rm32() ) ) );
                    else if ( 7 == _reg ) // fdivr m32fp
                        poke_fp( 0, do_f80_div( x87_operand_m32( get_rm32() ), peek_fp( 0 ) ) );
                    else
                        unhandled();
                }
                break;
            }
            case 0xd9:
            {
                uint8_t op1 = get_rip8();
                uint8_t offset = ( op1 & 7 );
                if ( op1 >= 0xc0 && op1 <= 0xc7 ) // fld st(i)
                    push_fp( peek_fp( offset ) );
                else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fxch st(i)
                    x87_fxch( offset );
                else if ( 0xd0 == op1 ) // fnop
                    {}
                else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fstp1 st(i). an undocumented alias of fstp st(i)
                {
                    poke_fp( offset, peek_fp( 0 ) );
                    pop_fp();
                }
                else if ( 0xe0 == op1 ) // fchs
                    poke_fp( 0, do_f80_chs( peek_fp( 0 ) ) );
                else if ( 0xe1 == op1 ) // fabs
                    poke_fp( 0, do_f80_fabs( peek_fp( 0 ) ) );
                else if ( 0xe4 == op1 ) // ftst
                    set_x87_status_compare( x87_compare( peek_fp( 0 ), f80_from_f( 0.0 ), true ) );
                else if ( 0xe5 == op1 ) // fxam
                    x87_fxam();
                else if ( op1 >= 0xe8 && op1 <= 0xee ) // load one of various constants
                    push_fp( x87_constant( offset ) );
                else if ( 0xf0 == op1 ) // f2xm1 -- compute 2 to the x minus 1
                    poke_fp( 0, x87_f2xm1( peek_fp( 0 ) ) );
                else if ( 0xf1 == op1 ) // fyl2x
                {
                    float80_t top = pop_fp();
                    poke_fp( 0, do_f80_mul( peek_fp( 0 ), do_f80_log2( top ) ) );
                }
                else if ( 0xf2 == op1 ) // fptan
                {
                    if ( !x87_trig_out_of_range() )
                    {
                        poke_fp( 0, do_f80_tan( peek_fp( 0 ) ) );
                        push_fp( 1.0L );
                    }
                }
                else if ( 0xf3 == op1 ) // fpatan. replace st(1) with arctan(st(1)/st(0)). must use atan2() (not atan()) to get the correct quadrant
                {
                    poke_fp( 1, do_f80_atan2( peek_fp( 1 ), peek_fp( 0 ) ) );
                    pop_fp();
                }
                else if ( 0xf4 == op1 ) // fxtract extract exponent and significand
                    x87_fxtract();
                else if ( 0xf5 == op1 ) // fprem1  ieee partial remainder; round() not trunc() for Q
                    x87_fprem( true );
                else if ( 0xf6 == op1 ) // fdecstp decrement stack top
                {
                    if ( 0 == fp_sp )
                        fp_sp = _countof( fregs ) - 1;
                    else
                        fp_sp--;
                }
                else if ( 0xf7 == op1 ) // fincstp increment stack top
                    fp_sp = ( fp_sp + 1 ) % _countof( fregs );
                else if ( 0xf8 == op1 ) // fprem  use trunc(), not round()
                    x87_fprem( false );
                else if ( 0xf9 == op1 ) // fyl2xp1    replace st(1) with st(1) * log2( st(0) + 1.0 ) and pop
                {
                    float80_t top = pop_fp();
                    poke_fp( 0, x87_fyl2xp1( top, peek_fp( 0 ) ) );
                }
                else if ( 0xfa == op1 ) // fsqrt
                    poke_fp( 0, x87_sqrt( peek_fp( 0 ) ) );
                else if ( 0xfb == op1 ) // fsincos
                {
                    if ( !x87_trig_out_of_range() )
                    {
                        float80_t top = peek_fp( 0 );
                        poke_fp( 0, do_f80_sin( top ) );
                        push_fp( do_f80_cos( top ) );
                    }
                }
                else if ( 0xfc == op1 ) // frndint. round st(0) to an integer
                    poke_fp( 0, x87_frndint( peek_fp( 0 ) ) );
                else if ( 0xfd == op1 ) // fscale
                    poke_fp( 0, x87_fscale( peek_fp( 0 ), peek_fp( 1 ) ) );
                else if ( 0xfe == op1 ) // fsin
                {
                    if ( !x87_trig_out_of_range() )
                        poke_fp( 0, do_f80_sin( peek_fp( 0 ) ) );
                }
                else if ( 0xff == op1 ) // fcos
                {
                    if ( !x87_trig_out_of_range() )
                        poke_fp( 0, do_f80_cos( peek_fp( 0 ) ) );
                }
                else if ( op1 >= 0xc0 )
                    unhandled();
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fld m32fp. pushes m32fp onto the fpu register stack
                        push_fp( x87_load_m32( getui32( effective_address() ) ) );
                    else if ( 2 == _reg ) // fst m32fp copy st to m32fp
                        set_rmfloat( x87_to_m32( peek_fp( 0 ) ) );
                    else if ( 3 == _reg ) // fstp m32fp copy st to m32fp and pop register stack
                        set_rmfloat( x87_to_m32( pop_fp() ) );
                    else if ( 4 == _reg ) // fldenv m14/28byte  loads the control, status, and tag words from memory
                        x87_load_env( effective_address() );
                    else if ( 5 == _reg ) // fldcw  load fpu control word from m2byte
                    {
                        x87_fpu_control_word = get_rm16();
                        set_x87_control_word( x87_fpu_control_word );
                    }
                    else if ( 6 == _reg ) // fnstenv m14/28byte  stores the control, status, and tag words in memory, then masks all exceptions
                    {
                        x87_store_env( effective_address() );
                        x87_fpu_control_word |= 0x3f;
                        set_x87_control_word( x87_fpu_control_word );
                    }
                    else if ( 7 == _reg ) // fnstcw m2byte. store fpu control word to m2byte
                        set_rm16( x87_fpu_control_word );
                    else
                        unhandled();
                }
                break;
            }
            case 0xda:
            {
                uint8_t op1 = get_rip8();
                uint8_t offset = op1 & 7;
                if ( op1 >= 0xc0 && op1 <= 0xc7 ) // move if below
                {
                    if ( check_condition( ccB ) )
                        poke_fp( 0, peek_fp( offset ) );
                }
                else if ( op1 >= 0xc8 && op1 <= 0xcf ) // move if equal
                {
                    if ( check_condition( ccE ) )
                        poke_fp( 0, peek_fp( offset ) );
                }
                else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // move if below or equal
                {
                    if ( check_condition( ccBE ) )
                        poke_fp( 0, peek_fp( offset ) );
                }
                else if ( op1 >= 0xd8 && op1 <= 0xdf ) // move if unordered
                {
                    if ( check_condition( ccU ) )
                        poke_fp( 0, peek_fp( offset ) );
                }
                else if ( 0xe9 == op1 ) // fucompp. compare st(0) with st(1) and pop register stack twice
                {
                    float80_t f0 = pop_fp();
                    float80_t f1 = pop_fp();
                    set_x87_status_compare( x87_compare( f0, f1, false ) );
                }
                else if ( op1 >= 0xc0 )
                    unhandled();
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fiadd m32int  add m32int to st(0) and store in st(0)
                        poke_fp( 0, do_f80_add( f80_from_d( (double) (int32_t) get_rm32() ), peek_fp( 0 ) ) );
                    else if ( 1 == _reg ) // fimul m32int  multiply st(0) by m32int and store in st(0)
                        poke_fp( 0, do_f80_mul( f80_from_d( (double) (int32_t) get_rm32() ), peek_fp( 0 ) ) );
                    else if ( 2 == _reg ) // ficom m32int  compare st(0) with m32int
                        set_x87_status_compare( x87_compare( peek_fp( 0 ), f80_from_d( (double) (int32_t) get_rm32() ), true ) );
                    else if ( 3 == _reg ) // ficomp m32int  compare st(0) with m32int and pop
                        set_x87_status_compare( x87_compare( pop_fp(), f80_from_d( (double) (int32_t) get_rm32() ), true ) );
                    else if ( 4 == _reg ) // fisub m32int  subtract m32int from st(0) and store in st(0)
                        poke_fp( 0, do_f80_sub( peek_fp( 0 ), f80_from_d( (double) (int32_t) get_rm32() ) ) );
                    else if ( 5 == _reg ) // fisubr m32int  subtract st(0) from m32int and store in st(0)
                        poke_fp( 0, do_f80_sub( f80_from_d( (double) (int32_t) get_rm32() ), peek_fp( 0 ) ) );
                    else if ( 6 == _reg ) // fidiv m32int  divide st(0) by m32int and store in st(0)
                        poke_fp( 0, do_f80_div( peek_fp( 0 ), f80_from_d( (double) (int32_t) get_rm32() ) ) );
                    else if ( 7 == _reg ) // fidivr m32int  divide m32int by st(0) and store in st(0)
                        poke_fp( 0, do_f80_div( f80_from_d( (double) (int32_t) get_rm32() ), peek_fp( 0 ) ) );
                    else
                        unhandled();
                }
                break;
            }
            case 0xdb:
            {
                uint8_t op1 = get_rip8();
                uint8_t offset = op1 & 7;
                if ( op1 >= 0xc0 && op1 <= 0xc7 ) // fcmovnb  move if not below
                {
                    if ( check_condition( ccNB ) )
                        poke_fp( 0, peek_fp( offset ) );
                }
                else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fcmovne  move if not equal
                {
                    if ( check_condition( ccNE ) )
                        poke_fp( 0, peek_fp( offset ) );
                }
                else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fcmovnbe  move if not below or equal
                {
                    if ( check_condition( ccNBE ) )
                        poke_fp( 0, peek_fp( offset ) );
                }
                else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fcmovnu  move if not unordered
                {
                    if ( check_condition( ccNU ) )
                        poke_fp( 0, peek_fp( offset ) );
                }
                else if ( op1 >= 0xe8 && op1 <= 0xef ) // fucomi st, st(i)
                    set_eflags_from_fcc( x87_compare( peek_fp( 0 ), peek_fp( offset ), false ) );
                else if ( op1 >= 0xf0 && op1 <= 0xf7 ) // fcomi st, st(i)  compare st(0) with st(i) and set status flags
                    set_eflags_from_fcc( x87_compare( peek_fp( 0 ), peek_fp( offset ), true ) );
                else if ( 0xe2 == op1 ) // fnclex  clear fpu exception flags
                    x87_fpu_status_word &= ~0x80ff; // clear exception flags and busy bit
                else if ( 0xe3 == op1 ) // fninit
                    x87_init();
                else if ( 0xe0 == op1 || 0xe1 == op1 || 0xe4 == op1 ) // feni, fdisi, fsetpm: 8087 and 80287 instructions that later CPUs ignore
                    {}
                else if ( op1 >= 0xc0 )
                    unhandled();
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fild m32int
                        push_fp( (double) (int32_t) get_rm32() );
                    else if ( 1 == _reg ) // fisttp m32int
                        set_rm32( x87_to_int<int32_t>( pop_fp(), true ) );
                    else if ( 2 == _reg ) // fist m32int   store st(0) in m32int
                        set_rm32( x87_to_int<int32_t>( peek_fp( 0 ), false ) );
                    else if ( 3 == _reg ) // fistp m32int
                        set_rm32( x87_to_int<int32_t>( pop_fp(), false ) );
                    else if ( 5 == _reg ) // fld m80fp  push m80fp onto the fpu register stack
                    {
                        float80_t f80;
                        memcpy( f80.get_bytes(), getmem( effective_address() ), 10 );
                        push_fp( f80 );
                    }
                    else if ( 7 == _reg ) // fstp m80fp  copy top of stack to m80fp and pop it
                    {
                        float80_t f80 = pop_fp();
                        memcpy( getmem( effective_address() ), f80.get_bytes(), 10 );
                    }
                    else
                        unhandled(); // _reg 4 and 6 are reserved for this opcode
                }
                break;
            }
            case 0xdc:
            {
                uint8_t op1 = get_rip8();
                uint8_t offset = op1 & 7;
                if ( op1 >= 0xc0 && op1 <= 0xc7 ) // fadd st(i), st(0)
                    poke_fp( offset, do_f80_add( peek_fp( offset ), peek_fp( 0 ) ) );
                else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fmul st(i), st(0)
                    poke_fp( offset, do_f80_mul( peek_fp( offset ), peek_fp( 0 ) ) );
                else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fcom2 st(i). an undocumented alias of fcom st(i)
                    set_x87_status_compare( x87_compare( peek_fp( 0 ), peek_fp( offset ), true ) );
                else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fcomp3 st(i). an undocumented alias of fcomp st(i)
                {
                    set_x87_status_compare( x87_compare( peek_fp( 0 ), peek_fp( offset ), true ) );
                    pop_fp();
                }
                else if ( op1 >= 0xe0 && op1 <= 0xe7 ) // fsubr st(i), st(0)
                    poke_fp( offset, do_f80_sub( peek_fp( 0 ), peek_fp( offset ) ) );
                else if ( op1 >= 0xe8 && op1 <= 0xef ) // fsub st(i), st(0)
                    poke_fp( offset, do_f80_sub( peek_fp( offset ), peek_fp( 0 ) ) );
                else if ( op1 >= 0xf0 && op1 <= 0xf7 ) // fdivr st(i), st(0)
                    poke_fp( offset, do_f80_div( peek_fp( 0 ), peek_fp( offset ) ) );
                else if ( op1 >= 0xf8 && op1 <= 0xff ) // fdiv st(i), st(0)
                    poke_fp( offset, do_f80_div( peek_fp( offset ), peek_fp( 0 ) ) );
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fadd m64fp
                        poke_fp( 0, do_f80_add( peek_fp( 0 ), x87_operand_m64( get_rm64() ) ) );
                    else if ( 1 == _reg ) // fmul m64fp
                        poke_fp( 0, do_f80_mul( peek_fp( 0 ), x87_operand_m64( get_rm64() ) ) );
                    else if ( 2 == _reg ) // fcom m64fp
                        set_x87_status_compare( x87_compare( peek_fp( 0 ), f80_from_d( get_rmdouble() ), true ) );
                    else if ( 3 == _reg ) // fcomp m64fp
                        set_x87_status_compare( x87_compare( pop_fp(), f80_from_d( get_rmdouble() ), true ) );
                    else if ( 4 == _reg ) // fsub m64fp
                        poke_fp( 0, do_f80_sub( peek_fp( 0 ), x87_operand_m64( get_rm64() ) ) );
                    else if ( 5 == _reg ) // fsubr m64fp
                        poke_fp( 0, do_f80_sub( x87_operand_m64( get_rm64() ), peek_fp( 0 ) ) );
                    else if ( 6 == _reg ) // fdiv m64fp
                        poke_fp( 0, do_f80_div( peek_fp( 0 ), x87_operand_m64( get_rm64() ) ) );
                    else if ( 7 == _reg ) // fdivr m64fp
                        poke_fp( 0, do_f80_div( x87_operand_m64( get_rm64() ), peek_fp( 0 ) ) );
                    else
                        unhandled();
                }
                break;
            }
            case 0xdd:
            {
                uint8_t op1 = get_rip8();
                uint8_t offset = op1 & 7;
                if ( op1 >= 0xc0 && op1 <= 0xc7 ) // ffree st(i)  mark register as empty
                    x87_set_empty( offset, true );
                else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fxch4 st(i). an undocumented alias of fxch st(i)
                    x87_fxch( offset );
                else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fst st(i)
                    poke_fp( offset, peek_fp( 0 ) );
                else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fstp st(i)
                {
                    poke_fp( offset, peek_fp( 0 ) );
                    pop_fp();
                }
                else if ( op1 >= 0xe0 && op1 <= 0xe7 ) // fucom st(i).  compare st(0) with st(i)
                    set_x87_status_compare( x87_compare( peek_fp( 0 ), peek_fp( offset ), false ) );
                else if ( op1 >= 0xe8 && op1 <= 0xef ) // fucomp st(i).  compare st(0) with st(i) and pop
                {
                    set_x87_status_compare( x87_compare( peek_fp( 0 ), peek_fp( offset ), false ) );
                    pop_fp();
                }
                else if ( op1 >= 0xc0 )
                    unhandled();
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fld m64fp. convert then push double on the fp stack
                        push_fp( x87_load_m64( get_rm64() ) );
                    else if ( 1 == _reg ) // fisttp m64int
                    {
                        set_rm64( x87_to_int<int64_t>( pop_fp(), true ) );
                    }
                    else if ( 2 == _reg ) // fst m64fp  copy st(0) to m64fp
                        set_rmdouble( x87_to_m64( peek_fp( 0 ) ) );
                    else if ( 3 == _reg ) // fstp m64fp  copy st(0) to m64fp and pop register stack
                        set_rmdouble( x87_to_m64( pop_fp() ) );
                    else if ( 4 == _reg ) // frstor m94/108byte  restore fpu state
                        x87_frstor( effective_address() );
                    else if ( 6 == _reg ) // fnsave m94/108byte  save fpu state then reinitialize
                        x87_fsave( effective_address() );
                    else if ( 7 == _reg ) // fnstsw m2byte
                    {
                        update_x87_status_top();
                        set_rm16( x87_fpu_status_word );
                    }
                    else
                        unhandled();
                }
                break;
            }
            case 0xde:
            {
                uint8_t op1 = get_rip8();
                uint8_t offset = op1 & 7;
                if ( op1 >= 0xc0 && op1 <= 0xc7 ) // faddp st(i), st(0)
                {
                    poke_fp( offset, do_f80_add( peek_fp( offset ), peek_fp( 0 ) ) );
                    pop_fp();
                }
                else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fmulp st(i), st(0)
                {
                    poke_fp( offset, do_f80_mul( peek_fp( offset ), peek_fp( 0 ) ) );
                    pop_fp();
                }
                else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fcomp5 st(i). an undocumented alias of fcomp st(i)
                {
                    set_x87_status_compare( x87_compare( peek_fp( 0 ), peek_fp( offset ), true ) );
                    pop_fp();
                }
                else if ( 0xd9 == op1 ) // fcompp  compare st(0) with st(1) and pop register stack twice
                {
                    set_x87_status_compare( x87_compare( peek_fp( 0 ), peek_fp( 1 ), true ) );
                    pop_fp();
                    pop_fp();
                }
                else if ( op1 >= 0xe0 && op1 <= 0xe7 ) // fsubrp st(i), st(0)
                {
                    poke_fp( offset, do_f80_sub( peek_fp( 0 ), peek_fp( offset ) ) );
                    pop_fp();
                }
                else if ( op1 >= 0xe8 && op1 <= 0xef ) // fsubp st(i), st(0)
                {
                    poke_fp( offset, do_f80_sub( peek_fp( offset ), peek_fp( 0 ) ) );
                    pop_fp();
                }
                else if ( op1 >= 0xf0 && op1 <= 0xf7 ) // fdivrp st(i), st(0)
                {
                    poke_fp( offset, do_f80_div( peek_fp( 0 ), peek_fp( offset ) ) );
                    pop_fp();
                }
                else if ( op1 >= 0xf8 && op1 <= 0xff ) // fdivp st(i), st(0)
                {
                    poke_fp( offset, do_f80_div( peek_fp( offset ), peek_fp( 0 ) ) );
                    pop_fp();
                }
                else if ( op1 >= 0xc0 )
                    unhandled();
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fiadd m16int
                        poke_fp( 0, do_f80_add( peek_fp( 0 ), f80_from_d( (double) (int16_t) get_rm16() ) ) );
                    else if ( 1 == _reg ) // fimul m16int
                        poke_fp( 0, do_f80_mul( peek_fp( 0 ), f80_from_d((double) (int16_t) get_rm16() ) ) );
                    else if ( 2 == _reg ) // ficom m16int  compare st(0) with m16int
                        set_x87_status_compare( x87_compare( peek_fp( 0 ), f80_from_d( (double) (int16_t) get_rm16() ), true ) );
                    else if ( 3 == _reg ) // ficomp m16int  compare st(0) with m16int and pop
                        set_x87_status_compare( x87_compare( pop_fp(), f80_from_d( (double) (int16_t) get_rm16() ), true ) );
                    else if ( 4 == _reg ) // fisub m16int   subtract m16int from st(0) and store result in st(0)
                        poke_fp( 0, do_f80_sub( peek_fp( 0 ), f80_from_d(( double) (int16_t) get_rm16() ) ) );
                    else if ( 5 == _reg ) // fisubr m16int   subtract st(0) from m16int and store result in st(0)
                        poke_fp( 0, do_f80_sub( f80_from_d( (double) (int16_t) get_rm16() ), peek_fp( 0 ) ) );
                    else if ( 6 == _reg ) // fidiv m16int  divide st(0) by m16int and store in st(0)
                        poke_fp( 0, do_f80_div( peek_fp( 0 ), f80_from_d( (double) (int16_t) get_rm16() ) ) );
                    else if ( 7 == _reg ) // fidivr m16int  divide m16int by st(0) and store in st(0)
                        poke_fp( 0, do_f80_div( f80_from_d( (double) (int16_t) get_rm16() ), peek_fp( 0 ) ) );
                    else
                        unhandled();
                }
                break;
            }
            case 0xdf:
            {
                uint8_t op1 = get_rip8();
                uint8_t offset = op1 & 7;
                if ( ( op1 >= 0xe8 && op1 <= 0xef ) || // fucomip st, st(i)
                     ( op1 >= 0xf0 && op1 <= 0xf7 ) )  // fcomip st(0), st(i)
                {
                    set_eflags_from_fcc( x87_compare( peek_fp( 0 ), peek_fp( offset ), op1 >= 0xf0 ) );
                    pop_fp();
                }
                else if ( 0xe0 == op1 ) // fnstsw ax
                {
                    update_x87_status_top();
                    regs[ rax ].w = x87_fpu_status_word;
                }
                else if ( op1 >= 0xc0 && op1 <= 0xc7 ) // ffreep st(i). mark st(i) empty and pop
                {
                    x87_set_empty( offset, true );
                    pop_fp();
                }
                else if ( op1 >= 0xc8 && op1 <= 0xcf ) // fxch7 st(i). an undocumented alias of fxch st(i)
                    x87_fxch( offset );
                else if ( op1 >= 0xd0 && op1 <= 0xdf ) // fstp8 st(i) and fstp9 st(i). undocumented aliases of fstp st(i)
                {
                    poke_fp( offset, peek_fp( 0 ) );
                    pop_fp();
                }
                else if ( op1 >= 0xc0 )
                    unhandled();
                else if ( 0 == _prefix.sse2_repeat )
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fild m16int
                        push_fp( (double) (int16_t) get_rm16() );
                    else if ( 1 == _reg ) // fisttp m16int
                        set_rm16( x87_to_int<int16_t>( pop_fp(), true ) );
                    else if ( 2 == _reg ) // fist m16int   store st(0) in m16int
                        set_rm16( x87_to_int<int16_t>( peek_fp( 0 ), false ) );
                    else if ( 3 == _reg ) // fistp m16int   store st(0) in m16int and pop register stack
                        set_rm16( x87_to_int<int16_t>( pop_fp(), false ) );
                    else if ( 4 == _reg ) // fbld m80bcd  load a packed bcd integer from memory to the fpu stack
                    {
                        uint8_t * p = (uint8_t *) getmem( effective_address() );
                        bool negative = ( p[9] & 0x80 ) != 0;
                        int64_t val = 0;
                        for ( int b = 8; b >= 0; b-- )
                        {
                            val = val * 10 + ( ( p[b] >> 4 ) & 0x0f );
                            val = val * 10 + ( p[b] & 0x0f );
                        }
                        if ( negative )
                            val = -val;
                        float80_t f;
                        int64_to_ieee80( val, f.get_bytes() );
                        push_fp( f );
                    }
                    else if ( 5 == _reg ) // fild m64int   loads signed 64 bit integer converted to a float and pushed to fp stack
                    {
                        float80_t f;
                        int64_to_ieee80( (int64_t) get_rm64(), f.get_bytes() );
                        push_fp( f );
                    }
                    else if ( 6 == _reg ) // fbstp m80bcd  store the stack top as a packed bcd integer in memory and pops stack
                        x87_fbstp( effective_address() );
                    else if ( 7 == _reg ) // fistp m64int store st(0) as an m64int and pop fp stack
                    {
                        set_rm64( x87_to_int<int64_t>( pop_fp(), false ) );
                    }
                    else
                        unhandled();
                }
                else
                    unhandled();
                break;
            }
            case 0xe0: // loopne rel8    decrement count, jump short if count != 0 and ZF is false
            case 0xe1: // loope rel8     decrement count, jump short if count != 0 and ZF is true
            case 0xe2: // loop rel8      decrement count, jump short if count != 0
            {
                int8_t rel = get_rip8();
                bool count_zero;

                // LOOP counter width is selected by address size, not operand size.
                if ( mode32 )
                {
                    if ( 0x67 == _prefix.address_size )
                    {
                        regs[ rcx ].w--;
                        count_zero = ( 0 == regs[ rcx ].w );
                    }
                    else
                    {
                        regs[ rcx ].d--;
                        count_zero = ( 0 == regs[ rcx ].d );
                    }
                }
                else if ( 0x67 == _prefix.address_size )
                {
                    regs[ rcx ].q = (uint32_t) ( regs[ rcx ].d - 1 ); // zero-extend
                    count_zero = ( 0 == regs[ rcx ].d );
                }
                else
                {
                    regs[ rcx ].q--;
                    count_zero = ( 0 == regs[ rcx ].q );
                }

                if ( ( !count_zero ) && ( ( 0xe2 == op ) || ( ( 0xe1 == op ) && flag_z() ) || ( ( 0xe0 == op ) && !flag_z() ) ) )
                    rip += rel;
                break;
            }
            case 0xe3: // jcxz / jecxz / jrcxz rel8
            {
                int64_t rel = (int8_t) get_rip8();
                bool jump;

                // E3 counter width is selected by address size; REX.W and 0x66 are ignored.
                if ( mode32 )
                    jump = ( 0x67 == _prefix.address_size ) ? ( 0 == regs[ rcx ].w ) : ( 0 == regs[ rcx ].d );
                else
                    jump = ( 0x67 == _prefix.address_size ) ? ( 0 == regs[ rcx ].d ) : ( 0 == regs[ rcx ].q );

                if ( jump )
                    rip += rel;
                break;
            }
            case 0xe8: // call rel32
            {
                int64_t offset = (int32_t) get_rip32();
                near_branch();
                push( rip );
                rip += offset;
                break;
            }
            case 0xe9: // jmp cd  (relative to rip sign-extended 32-bit immediate)
            {
                int64_t offset = (int32_t) get_rip32();
                rip += offset;
                break;
            }
            case 0xeb: // jmp
            {
                int64_t offset = (int8_t) get_rip8();
                rip += offset;
                break;
            }
            case 0xf0: // lock (do nothing since there is just one thread and core supported)
            {
                goto _prefix_is_set; // don't wipe other prefixes that may have been set
            }
            case 0xf2: case 0xf3: // repeat or multibyte or bnd (memory protection)
            {
                _prefix.sse2_repeat = op;
                goto _prefix_is_set;
            }
            case 0xf4: // hlt
            {
                g_State |= stateEndEmulation; // exit this function and catch fire
                break;
            }
            case 0xf5: // cmc complement carry flag
            {
                setflag_c( ! flag_c() );
                break;
            }
            case 0xf6:
            {
                decode_rm();

                if ( 0 == _reg ) // test r/m8, imm8
                {
                    uint8_t val = get_rip8();
                    op_and( get_rm8(), val );
                }
                else if ( 2 == _reg ) // not r/m8   no status flags are updated
                    set_rm8( ~ get_rm8() );
                else if ( 3 == _reg ) // neg r/m8
                {
                    uint8_t val = get_rm8();
                    setflag_c( 0 != val );
                    uint8_t result = (uint8_t) ( 0 - val );
                    setflag_a( 0 != ( val & 0xf ) );
                    setflag_o( 0x80 == val );
                    set_rm8( result );
                    set_PSZ( result );
                }
                else if ( 4 == _reg ) // mul r/m8
                {
                    uint16_t result = (uint16_t) regs[ rax ].b * (uint16_t) get_rm8();
                    regs[ rax ].w = result;
                    setflag_CO( 0 != regs[ rax ].h ); // SF/ZF/AF/PF undefined
                }
                else if ( 5 == _reg ) // imul r/m8
                {
                    int16_t result = (int16_t) (int8_t) regs[ rax ].b * (int16_t) (int8_t) get_rm8();
                    regs[ rax ].w = (uint16_t) result;
                    setflag_CO( result != (int16_t) (int8_t) result ); // SF/ZF/AF/PF undefined
                }
                else if ( 6 == _reg ) // div r/m8
                {
                    uint16_t divisor = get_rm8();
                    if ( 0 == divisor )
                    {
                        // trap here
                    }
                    else
                    {
                        uint16_t dividend = regs[ rax ].w;
                        uint16_t quotient = dividend / divisor;
                        uint16_t remainder = dividend % divisor;

                        if ( quotient > 0xff )
                        {
                            // trap here: divide overflow
                        }
                        else
                        {
                            regs[ rax ].b = (uint8_t) quotient;
                            regs[ rax ].h = (uint8_t) remainder;
                        }
                    }
                    // flags undefined
                }
                else if ( 7 == _reg ) // idiv r/m8
                {
                    int16_t divisor = (int8_t) get_rm8();
                    if ( 0 == divisor )
                    {
                        // trap here
                    }
                    else
                    {
                        int16_t dividend = (int16_t) regs[ rax ].w;
                        int16_t quotient = dividend / divisor;
                        int16_t remainder = dividend % divisor;

                        if ( quotient < -128 || quotient > 127 )
                        {
                            // trap here: divide overflow
                        }
                        else
                        {
                            regs[ rax ].b = (uint8_t) (int8_t) quotient;
                            regs[ rax ].h = (uint8_t) (int8_t) remainder;
                        }
                    }
                    // flags undefined
                }
                else
                    unhandled();
                break;
            }
            case 0xf7:
            {
                decode_rm();

                if ( 0 == _reg ) // test r/m16, imm16   test r/m32, imm32   test r/m64, se( imm32 )
                {
                    if ( _rex.W )
                    {
                        uint64_t val = (int32_t) get_rip32();
                        op_and( get_rm64(), val );
                    }
                    else if ( 0x66 == _prefix.size )
                    {
                        uint16_t val = get_rip16();
                        op_and( get_rm16(), val );
                    }
                    else
                    {
                        uint32_t val = get_rip32();
                        op_and( get_rm32(), val );
                    }
                }
                else if ( 2 == _reg ) // not
                {
                    if ( _rex.W )
                        set_rm64( ~ get_rm64() );
                    else if ( 0x66 == _prefix.size )
                        set_rm16( ~ get_rm16() );
                    else
                        set_rm32( ~ get_rm32() );
                }
                else if ( 3 == _reg ) // neg
                {
                    if ( _rex.W )
                    {
                        uint64_t val = get_rm64();
                        setflag_c( 0 != val );
                        uint64_t result = 0 - val;
                        setflag_a( 0 != ( val & 0xf ) );
                        setflag_o( 0x8000000000000000ULL == val );
                        set_PSZ( result );
                        set_rm64( result );
                    }
                    else if ( 0x66 == _prefix.size )
                    {
                        uint16_t val = get_rm16();
                        setflag_c( 0 != val );
                        uint16_t result = (uint16_t) ( 0 - val );
                        setflag_a( 0 != ( val & 0xf ) );
                        setflag_o( 0x8000 == val );
                        set_PSZ( result );
                        set_rm16( result );
                    }
                    else
                    {
                        uint32_t val = get_rm32();
                        setflag_c( 0 != val );
                        uint32_t result = 0 - val;
                        setflag_a( 0 != ( val & 0xf ) );
                        setflag_o( 0x80000000U == val );
                        set_PSZ( result );
                        set_rm32( result );
                    }
                }
                else if ( 4 == _reg ) // mul
                {
                    if ( _rex.W ) // 64-bit: RDX:RAX = RAX * r/m64
                    {
                        uint64_t resultHigh;
                        uint64_t resultLow = CMultiply128::mul_u64_u64( regs[ rax ].q, get_rm64(), &resultHigh );
                        regs[ rax ].q = resultLow;
                        regs[ rdx ].q = resultHigh;
                        setflag_CO( 0 != resultHigh ); // SF/ZF/AF/PF undefined
                    }
                    else if ( 0x66 == _prefix.size ) // 16-bit: DX:AX = AX * r/m16
                    {
                        uint32_t result = (uint32_t) regs[ rax ].w * (uint32_t) get_rm16();
                        regs[ rax ].q = ( regs[ rax ].q & ~ (uint64_t) 0xffff ) | (uint16_t) result;
                        regs[ rdx ].q = ( regs[ rdx ].q & ~ (uint64_t) 0xffff ) | (uint16_t) ( result >> 16 );
                        setflag_CO( 0 != ( result >> 16 ) ); // SF/ZF/AF/PF undefined
                    }
                    else // 32-bit: EDX:EAX = EAX * r/m32
                    {
                        uint64_t result = (uint64_t) regs[ rax ].d * (uint64_t) get_rm32();
                        regs[ rax ].q = (uint32_t) result;
                        regs[ rdx ].q = (uint32_t) ( result >> 32 );
                        setflag_CO( 0 != ( result >> 32 ) ); // SF/ZF/AF/PF undefined
                    }
                }
                else if ( 5 == _reg ) // imul
                {
                    if ( _rex.W ) // 64-bit: RDX:RAX = RAX * r/m64
                    {
                        int64_t resultHigh;
                        uint64_t resultLow = CMultiply128::mul_s64_s64( (int64_t) regs[ rax ].q, (int64_t) get_rm64(), &resultHigh );
                        regs[ rax ].q = resultLow;
                        regs[ rdx ].q = (uint64_t) resultHigh;
                        int64_t expectedHigh = ( (int64_t) resultLow < 0 ) ? -1 : 0;
                        setflag_CO( resultHigh != expectedHigh ); // SF/ZF/AF/PF undefined
                    }
                    else if ( 0x66 == _prefix.size ) // 16-bit: DX:AX = AX * r/m16
                    {
                        int32_t result = (int32_t) (int16_t) regs[ rax ].w * (int32_t) (int16_t) get_rm16();
                        regs[ rax ].q = ( regs[ rax ].q & ~ (uint64_t) 0xffff ) | (uint16_t) result;
                        regs[ rdx ].q = ( regs[ rdx ].q & ~ (uint64_t) 0xffff ) | (uint16_t) ( result >> 16 );
                        setflag_CO( result != (int32_t) (int16_t) result ); // SF/ZF/AF/PF undefined
                    }
                    else // 32-bit: EDX:EAX = EAX * r/m32
                    {
                        int64_t result = (int64_t) (int32_t) regs[ rax ].d * (int64_t) (int32_t) get_rm32();
                        regs[ rax ].q = (uint32_t) result;
                        regs[ rdx ].q = (uint32_t) ( result >> 32 );
                        setflag_CO( result != (int64_t) (int32_t) result ); // SF/ZF/AF/PF undefined
                    }
                }
                else if ( 6 == _reg ) // div
                {
                    if ( _rex.W ) // 64-bit: RDX:RAX / r/m64 -> RAX quotient, RDX remainder
                    {
                        uint64_t divisor = get_rm64();
                        if ( 0 == divisor )
                        {
                            // trap here
                        }
                        else
                        {
                            struct UInt128_t dividend;
                            dividend.high = regs[ rdx ].q;
                            dividend.low = regs[ rax ].q;

                            uint64_t quotient, remainder;
                            if ( 0 == dividend.high ) // almost always true, and much faster
                            {
                                quotient = dividend.low / divisor;
                                remainder = dividend.low % divisor;
                            }
                            else
                                divideUInt128ByUInt64( dividend, divisor, quotient, remainder );

                            // quotient overflow if quotient doesn't fit in 64 bits (not handled yet)
                            regs[ rax ].q = quotient;
                            regs[ rdx ].q = remainder;
                        }
                    }
                    else if ( 0x66 == _prefix.size ) // 16-bit: DX:AX / r/m16 -> AX quotient, DX remainder
                    {
                        uint32_t divisor = get_rm16();
                        if ( 0 == divisor )
                        {
                            // trap here
                        }
                        else
                        {
                            uint32_t dividend = ( ( (uint32_t) regs[ rdx ].w ) << 16 ) | (uint32_t) regs[ rax ].w;
                            uint32_t quotient = dividend / divisor;
                            uint32_t remainder = dividend % divisor;

                            if ( quotient > 0xffffU )
                            {
                                // trap here: divide overflow
                            }
                            else
                            {
                                regs[ rax ].q = ( regs[ rax ].q & ~ (uint64_t) 0xffff ) | (uint16_t) quotient;
                                regs[ rdx ].q = ( regs[ rdx ].q & ~ (uint64_t) 0xffff ) | (uint16_t) remainder;
                            }
                        }
                    }
                    else // 32-bit: EDX:EAX / r/m32 -> EAX quotient, EDX remainder
                    {
                        uint64_t divisor = get_rm32();
                        if ( 0 == divisor )
                        {
                            // trap here
                        }
                        else
                        {
                            uint64_t dividend = ( (uint64_t) regs[ rdx ].d << 32 ) | (uint64_t) regs[ rax ].d;
                            uint64_t quotient = dividend / divisor;
                            uint64_t remainder = dividend % divisor;

                            if ( quotient > 0xffffffffULL )
                            {
                                // trap here: divide overflow
                            }
                            else
                            {
                                regs[ rax ].q = (uint32_t) quotient;
                                regs[ rdx ].q = (uint32_t) remainder;
                            }
                        }
                    }
                    // flags undefined
                }
                else if ( 7 == _reg ) // idiv
                {
                    if ( _rex.W ) // 64-bit: RDX:RAX / r/m64 -> RAX quotient, RDX remainder
                    {
                        int64_t divisor = (int64_t) get_rm64();
                        if ( 0 == divisor )
                        {
                            // trap here
                        }
                        else
                        {
                            struct Int128_t dividend;
                            dividend.high = (int64_t) regs[ rdx ].q;
                            dividend.low = regs[ rax ].q;

                            int64_t quotient, remainder;
                            if ( ( dividend.high == ( (int64_t) dividend.low >> 63 ) ) && ( -1 != divisor ) ) // the dividend fits in 64 bits
                            {
                                quotient = (int64_t) dividend.low / divisor;
                                remainder = (int64_t) dividend.low % divisor;
                            }
                            else
                                divide_i128_by_i64( dividend, divisor, quotient, remainder );

                            regs[ rax ].q = (uint64_t) quotient;
                            regs[ rdx ].q = (uint64_t) remainder;
                        }
                    }
                    else if ( 0x66 == _prefix.size ) // 16-bit: DX:AX / r/m16 -> AX quotient, DX remainder
                    {
                        int32_t divisor = (int16_t) get_rm16();
                        if ( 0 == divisor )
                        {
                            // trap here
                        }
                        else
                        {
                            uint32_t dividend_bits = ( (uint32_t) regs[ rdx ].w << 16 ) | (uint16_t) regs[ rax ].w;
                            int32_t dividend = (int32_t) dividend_bits;
                            int32_t quotient = dividend / divisor;
                            int32_t remainder = dividend % divisor;

                            if ( quotient < -32768 || quotient > 32767 )
                            {
                                // trap here: divide overflow
                            }
                            else
                            {
                                regs[ rax ].q = ( regs[ rax ].q & ~ (uint64_t) 0xffff ) | (uint16_t) (int16_t) quotient;
                                regs[ rdx ].q = ( regs[ rdx ].q & ~ (uint64_t) 0xffff ) | (uint16_t) (int16_t) remainder;
                            }
                        }
                    }
                    else // 32-bit: EDX:EAX / r/m32 -> EAX quotient, EDX remainder
                    {
                        int64_t divisor = (int32_t) get_rm32();
                        if ( 0 == divisor )
                        {
                            // trap here
                        }
                        else
                        {
                            uint64_t dividend_bits = ( (uint64_t) regs[ rdx ].d << 32 ) | (uint32_t) regs[ rax ].d;
                            int64_t dividend = (int64_t) dividend_bits;
                            int64_t quotient = dividend / divisor;
                            int64_t remainder = dividend % divisor;

                            if ( quotient < (int64_t) INT32_MIN || quotient > (int64_t) INT32_MAX )
                            {
                                // trap here: divide overflow
                            }
                            else
                            {
                                regs[ rax ].q = (uint32_t) (int32_t) quotient;
                                regs[ rdx ].q = (uint32_t) (int32_t) remainder;
                            }
                        }
                    }
                    // flags undefined
                }
                else
                    unhandled();
                break;
            }
            case 0xf8: { setflag_c( false ); break; } // clc
            case 0xf9: { setflag_c( true ); break; } // stc
            case 0xfa: { setflag_i( false ); break; } // cli
            case 0xfb: { setflag_i( true ); break; } // sti
            case 0xfc: { setflag_d( false ); break; } // cld
            case 0xfd: { setflag_d( true ); break; } // std
            case 0xfe:
            {
                decode_rm();
                switch( _reg )
                {
                    case 0: // inc r/m8. carry is unaffected
                    {
                        uint8_t * pdst = get_rm_ptr8();
                        *pdst = *pdst + 1;
                        set_PSZ( *pdst );
                        setflag_a( 0 == ( *pdst & 0xf ) );
                        setflag_o( 0x80 == *pdst );
                        break;
                    }
                    case 1: // dec r/m8
                    {
                        uint8_t * pdst = get_rm_ptr8();
                        *pdst = *pdst - 1;
                        set_PSZ( *pdst );
                        setflag_a( 0xf == ( *pdst & 0xf ) );
                        setflag_o( 0x7f == *pdst );
                        break;
                    }
                    default: unhandled();
                }
                break;
            }
            case 0xff:
            {
                decode_rm();
                switch( _reg )
                {
                    case 0: // inc r/m. carry is unaffected
                    {
                        if ( _rex.W )
                        {
                            uint64_t val = 1 + get_rm64();
                            set_PSZ( val );
                            setflag_a( 0 == ( val & 0xf ) );
                            setflag_o( val == ( 1ull << 63 ) );
                            set_rm64( val );
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            uint16_t val = 1 + get_rm16();
                            set_PSZ( val );
                            setflag_a( 0 == ( val & 0xf ) );
                            setflag_o( val == ( 1u << 15 ) );
                            set_rm16( val );
                        }
                        else
                        {
                            uint32_t val = 1 + get_rm32();
                            set_PSZ( val );
                            setflag_a( 0 == ( val & 0xf ) );
                            setflag_o( val == ( 1u << 31 ) );
                            set_rm32( val );
                        }
                        break;
                    }
                    case 1: // dec r/m
                    {
                        if ( _rex.W )
                        {
                            uint64_t val = get_rm64() - 1;
                            set_PSZ( val );
                            setflag_a( 0xf == ( val & 0xf ) );
                            setflag_o( val == ( ( 1ull << 63 ) - 1 ) );
                            set_rm64( val );
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            uint16_t val = get_rm16() - 1;
                            set_PSZ( val );
                            setflag_a( 0xf == ( val & 0xf ) );
                            setflag_o( val == ( ( 1u << 15 ) - 1 ) );
                            set_rm16( val );
                        }
                        else
                        {
                            uint32_t val = get_rm32() - 1;
                            set_PSZ( val );
                            setflag_a( 0xf == ( val & 0xf ) );
                            setflag_o( val == ( ( 1u << 31 ) - 1 ) );
                            set_rm32( val );
                        }
                        break;
                    }
                    case 2: // call
                    {
                        uint64_t target = mode32 ? get_rm32() : get_rm64();
                        near_branch();
                        push( rip );
                        rip = target;
                        break;
                    }
                    case 3: // call  (inter-segment)
                        unhandled();
                    case 4: // jmp near absolute indirect. rip = 64 bit offset from r/m
                    {
                        rip = mode32 ? get_rm32() : get_rm64();
                        break;
                    }
                    case 5: // jmp  (inter-segment)
                        unhandled();
                    case 6: // push
                    {
                        if ( stack16() )
                            push( get_rm16() );
                        else if ( mode32 )
                            push( get_rm32() );
                        else
                            push( get_rm64() );
                        break;
                    }
                    default: unhandled();
                }
                break;
            }
            default:
            {
                printf( "default unhandled opcode %#x. rip (which advanced) is currently at %#" PRIx64 "\n", op, rip );
                unhandled();
            }
        } //switch
    } //for

    return instruction_count;
} //run
