/*
    This is an AMD64 emulator. It supports just real mode, long mode, 64-bit mode.
    Integer, x87, and SSE2 are partially implemented. No other vector instructions are implemented at all (MMX/AVX/etc.).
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
static const char * float_d9_e8[ 7 ] = { "fld1", "fldl2t", "fldl2e", "fldpi", "fldgl2", "fldln2", "fldz" };
static const double float_d9_e8_constants[ 7 ] = { 1.0, 3.3219280949, 1.44269504088, 3.14159265358979, 0.301029995664, 0.6931471805599453, 0.0 };
static const char * float_d9_f0[ 8 ] = { "f2xm1 st", "fyl2x st1, st", "fptan st", "fpatan st1, st", "extract st", "fprem1 st st1", "fdecstp", "fincstp" };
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

void x64::trace_state()
{
    uint64_t rip_save = rip;
    PrefixInfo prefix_save = _prefix;
    uint8_t op = getui8( rip );
    if ( ( 0x66 == op ) || ( 0x67 == op ) || ( !mode32 && ( op >= 0x40 ) && ( op <= 0x4f ) ) ||
         ( 0xf3 == op ) || ( 0xf2 == op ) ) // skip prefix opcodes and show them with their target instruction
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
            snprintf( symbol_offset, _countof( symbol_offset ), " + %llx", offset );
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
                    if ( 0 != _prefix.size )
                        unhandled();
                    if ( 0xf3 == _prefix.sse2_repeat ) // cvttps2dq xmm1, xmm2/m128   convert 4 packed floats to signed dwords using trucation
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
                        unhandled(); // mmx not supported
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
                        unhandled(); // mmx not supported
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
                case 0xae: // stmxcsr / ldmxcsr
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
                        if ( 2 == _reg )
                            tracer.Trace( "ldmxcsr %s\n", rm_string( 8 ) );
                        else if ( 3 == _reg )
                            tracer.Trace( "stmxcsr %s\n", rm_string( 8 ) );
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
                case 0xd2:
                {
                    decode_rm();
                    if ( 0 != _prefix.sse2_repeat )
                        unhandled();
                    if ( 0x66 == _prefix.size ) // psrld xmm1, xmm2/m128   shift dwords in xmm1 right by amount specified
                        tracer.Trace( "paddq, %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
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
                        tracer.Trace( "paddq, %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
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
                        tracer.Trace( "pmulhuw %s, %s\n", xmm_names[ _reg ], rm_string( 8, true ) );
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
        case 0x2e: // prefix for CS or branch not taken prediction
        {
            tracer.Trace( "prefixCS_Branch  # ignored\n" );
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
        case 0x3e: // prefix for DS or branch prediction
        {
            tracer.Trace( "prefixDS_Branch  # ignored\n" );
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
        {
            tracer.Trace( "nop\n" ); // aka exch ax ax
            break;
        }
        case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: // xchg ax, r  (widths 16, 32, 64)
        {
            _rm = op & 0xf;
            if ( 0 != _prefix.rex )
            {
                decode_rex();
                if ( _rex.W )
                    tracer.Trace( "xchg rax, %s\n", register_names[ _rm ] );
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
            else if ( 0xe0 == op1 )
                tracer.Trace( "fchs\n" );
            else if ( 0xe1 == op1 )
                tracer.Trace( "fabs\n" );
            else if ( 0xe4 == op1 )
                tracer.Trace( "test\n" );
            else if ( 0xe5 == op1 )
                tracer.Trace( "fxam\n" );
            else if ( op1 >= 0xe8 && op1 <= 0xee )
                tracer.Trace( "%s  # %lf\n", float_d9_e8[ op1 & 7 ], float_d9_e8_constants[ op1 & 7 ] );
            else if ( op1 >= 0xf0 && op1 <= 0xf7 )
                tracer.Trace( "%s\n", float_d9_f0[ op1 & 7 ] );
            else if ( op1 >= 0xf8 && op1 <= 0xff )
                tracer.Trace( "%s\n", float_d9_f8[ op1 & 7 ] );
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
                    tracer.Trace( "fnldenv %s\n", rm_string( 8 ) );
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
            else if ( 0xe3 == op1 ) // finit
                tracer.Trace( "finit\n" );
            else
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fild m32int
                    tracer.Trace( "fild %d\n", get_rip32() );
                else if ( 1 == _reg ) // fisttp m32int   store st(0) in m32int with truncation
                    tracer.Trace( "fisstp %s  # m32int\n", rm_string( 4 ) );
                else if ( 2 == _reg ) // fstp m32int   store st(0) in m32int
                    tracer.Trace( "fist %s  # m32int\n", rm_string( 4 ) );
                else if ( 3 == _reg ) // fistp m32int
                    tracer.Trace( "fistp %s  # m32int\n", rm_string( 4 ) );
                else if ( 4 == _reg ) // nop, clear exceptions, init fp unit
                    tracer.Trace( "f nop of some sort\n" );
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
            else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fst st(i)
                tracer.Trace( "fst st(%u), st(0)\n", op1 & 7 );
            else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fstp st(i)
                tracer.Trace( "fstp st(%u), st(0)\n", op1 & 7 );
            else if ( op1 >= 0xe0 && op1 <= 0xe7 ) // fucom st(i).  compare st(0) with st(i)
                tracer.Trace( "fucom st(%u)\n", op1 & 7 );
            else if ( op1 >= 0xe8 && op1 <= 0xef ) // fucomp st(i).  compare st(0) with st(i) and pop
                tracer.Trace( "fucomp st(%u)\n", op1 & 7 );
            else
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fld m64fp. convert then push double on the fp stack
                    tracer.Trace( "fld %s\n", rm_string( 8 ) );
                else if ( 1 == _reg ) // fisttp m64int   store st(0) in m64int with truncation
                    tracer.Trace( "fisstp %s  # m64int\n", rm_string( 4 ) );
                else if ( 2 == _reg ) // fst m64fp   copy st(0) to m64fp
                    tracer.Trace( "fst %s\n", rm_string( 8 ) );
                else if ( 3 == _reg ) // fstp m64fp  copy st(0) to m64fp and pop register stack
                    tracer.Trace( "fstp %s\n", rm_string( 8 ) );
                else if ( 4 == _reg ) // frstor m108byte  restore fpu state
                    tracer.Trace( "frstor %s\n", rm_string( 8 ) );
                else if ( 6 == _reg ) // fsave m108byte  save fpu state then reinitialize
                    tracer.Trace( "fsave %s\n", rm_string( 8 ) );
                else if ( 7 == _reg ) // fstsw m2byte
                    tracer.Trace( "fstsw %s\n", rm_string( 8 ) );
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
            else if ( 0 == _prefix.sse2_repeat )
            {
                rip--;
                decode_rm();
                if ( 0 == _reg ) // fild m16int
                    tracer.Trace( "fild %s  # m16int\n", rm_string( 2 ) );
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

double round_double_from_double( double d, uint8_t rm )
{
    if ( my_isnan( d ) || isinf( d ) )
        return d;

    if ( ROUNDING_MODE_NEAREST == rm ) // nearest
        return round( d );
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

    if ( d > (double) std::numeric_limits<T>::max() )
        return indefinite;

    if ( d < (double) std::numeric_limits<T>::min() )
        return indefinite;

    return (T) d;
} //round_i_from_double

#if NATIVE_X87_LONG_DOUBLE

    long double round_ldouble_from_ldouble( long double d, uint8_t rm )
    {
        if ( my_isnan( d ) || isinf( d ) )
            return d;

        if ( ROUNDING_MODE_NEAREST == rm ) // nearest
            return roundl( d );
        if ( ROUNDING_MODE_FLOOR == rm ) // towards -infinity
            #if defined( __clang__ ) && defined( _WIN32 ) // clang version 19.1.5 Target: x86_64-pc-windows-msvc doesn't provide floorl or ceill
                return floor( (double) d );
            #else
                return floorl( d );
            #endif

        if ( ROUNDING_MODE_CEILING == rm ) // towards +infinity
            #if defined( __clang__ ) && defined( _WIN32 )
                return ceil( (double) d );
            #else
                return ceill( d );
            #endif

        assert( ROUNDING_MODE_TRUNCATE == rm );
        return truncl( d ); // towards 0 (truncate)
    } //round_ldouble_from_ldouble

#endif //NATIVE_X87_LONG_DOUBLE

void x64::push_fp( float80_t f80 )
{
    if ( 0 == fp_sp )
        fp_sp = _countof( fregs ) - 1;
    else
        fp_sp--;

    fregs[ fp_sp ] = f80;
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
    fregs[ ( offset + fp_sp ) % _countof( fregs ) ] = f80;
    trace_fregs();
} //poke_fp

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

template <typename T> T top2bits( T x )
{
    return ( 3 & ( x >> ( 6 + ( sizeof( T ) - 1 ) * 8 ) ) );
} //top2bits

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
        regs[ rdi ].d = (uint32_t) ( regs[ rdi ].d + adjustment );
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
        regs[ rax ].d = getui32( address );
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
        regs[ rsi ].d = (uint32_t) ( regs[ rsi ].d + adjustment );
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
        regs[ rsi ].d = (uint32_t) ( regs[ rsi ].d + adjustment );
        regs[ rdi ].d = (uint32_t) ( regs[ rdi ].d + adjustment );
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
        regs[ rsi ].d = (uint32_t) ( regs[ rsi ].d + adjustment );
        regs[ rdi ].d = (uint32_t) ( regs[ rdi ].d + adjustment );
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
        regs[ rdi ].d = (uint32_t) ( regs[ rdi ].d + adjustment );
    else
        regs[ rdi ].q += adjustment;
} //op_scas

template <typename T> T x64::op_sub( T a, T b, bool borrow )
{
#if !defined(__APPLE__) && !defined(__mc68000__) && !defined( __ARM_32BIT_STATE )
    static_assert( std::is_unsigned_v<T>, "Template parameter must be an unsigned type." );
#endif
    T result = a - b - (T) borrow;
    set_PSZ( result );
    setflag_c( ( a < b ) || ( ( a - b ) < (T) borrow ) ); // borrow if a < (b + borrow).

    // Overflow occurs when subtracting a positive from a negative gives a positive or subtracting a negative from a positive gives a negative.
    using ST = std::make_signed_t<T>;
    ST a_s = (ST) a;
    ST b_s = (ST) b;
    ST result_s = (ST) result;
    setflag_o( ( ( a_s ^ b_s ) < 0 ) && ( ( a_s ^ result_s ) < 0 ) ); // Overflow is detected if signs were different AND the result's sign is also different.
    setflag_a( ( 0 != ( ( ( a & 0xf ) - ( b & 0xf ) - (T) borrow ) & ~0xf ) ) );
    return result;
} //op_sub

template <typename T> T x64::op_add( T a, T b, bool carry )
{
#if !defined(__APPLE__) && !defined(__mc68000__) && !defined( __ARM_32BIT_STATE )
    static_assert( std::is_unsigned_v<T>, "Template parameter must be an unsigned type." );
#endif
    T result = a + b + (T) carry;
    set_PSZ( result );
    setflag_c( ( ( result < a || result < b ) ) || ( result < ( a + b ) ) );
    setflag_o( ( ! highest_bit( a ^ b ) ) && ( highest_bit( a ^ result ) ) );
    setflag_a( 0 != ( ( ( a & 0xf ) + ( b & 0xf ) + (T) carry ) & 0x10 ) );
    return result;
} //op_add

template <typename T> T x64::op_xor( T a, T b )
{
    a ^= b;
    set_PSZ( a );
    reset_CO();
    return a;
} //op_xor

template <typename T> T x64::op_and( T a, T b )
{
    a &= b;
    set_PSZ( a );
    reset_CO();
    return a;
} //op_and

template <typename T> T x64::op_or( T a, T b )
{
    a |= b;
    set_PSZ( a );
    reset_CO();
    return a;
} //op_or

template <typename T> void x64::do_math( uint8_t math, T * pdst, T src )
{
#if !defined(__APPLE__) && !defined(__mc68000__) && !defined( __ARM_32BIT_STATE )
    static_assert(std::is_unsigned_v<T>, "Template parameter must be an unsigned type.");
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

template <typename T> void x64::op_sal( T * pval, uint8_t shift ) // aka shl
{
    assert( 0 != shift );
    T original = *pval;
    if ( 1 == shift )
        setflag_o( 3 == top2bits( original ) );

    const size_t bitWidth = sizeof ( T ) * 8;
    if ( shift <= bitWidth )
    {
        T mask = (T) 1 << ( bitWidth - shift );
        setflag_c( 0 != ( original & mask) );
    }

    T result = ( shift < bitWidth ) ? (T) ( original << shift ) : 0;
    *pval = result;
    set_PSZ( result );
} //op_sal

template <typename T> void x64::op_shr( T * pval, uint8_t shift )
{
    assert( 0 != shift );
    T original = *pval;
    if ( 1 == shift )
        setflag_o( highest_bit( original ) );
    const size_t bitWidth = sizeof ( T ) * 8;
    T result;
    if ( shift <= bitWidth )
    {
        result = original >> ( shift - 1 );
        setflag_c( 0 != ( result & 1 ) );
        result >>= 1;
    }
    else
        result = 0;
    *pval = result;
    set_PSZ( result );
} //op_shr

template <typename T> void x64::op_sar( T * pval, uint8_t shift )
{
    assert( 0 != shift );
    using ST = std::make_signed_t<T>;
    ST original = *pval;
    if ( 1 == shift )
        setflag_o( false );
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
    printf( "\n  instruction_start: %llx, rip %llx, op %x, base %llx, mem_size %llx, stack_top %llx, stack_size %llx\n", _instruction_start, rip, getui8( rip ), base, mem_size, stack_top, stack_size );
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

void x64::decode_sib()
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

inline void x64::decode_rex()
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

void x64::decode_rm()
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

// Prefix 0x67 in 64-bit mode could be applied here by accessing all registers including SIB as .d instead of .q.
// In practice, it'll have no impact for apps build with clang++ and g++, so the performance cost isn't worth it.

uint64_t x64::effective_address()
{
    uint64_t ea;

    if ( _mod < 3 )
    {
        if ( 4 == ( _rm & 7 ) ) // SIB byte is used
        {
            if ( 0 == _mod )
            {
                if ( 4 == _sibIndex )
                {
                    if ( 5 == ( _sibBase & 7 ) ) // [disp32]
                        ea = _displacement;
                    else // [base]
                        ea = regs[ _sibBase ].q;
                }
                else if ( 5 == ( _sibBase & 7 ) ) // [(index * s) + disp32]
                    ea = ( ( regs[ _sibIndex ].q << _sibScale ) + _displacement );
                else // [base + (index * s)]
                    ea = regs[ _sibBase ].q + ( regs[ _sibIndex ].q << _sibScale );
            }
            else // ( 1 == _mod || 2 == _mod )
            {
                if ( 4 == _sibIndex ) // [base + disp8]
                    ea = regs[ _sibBase ].q + _displacement;
                else // [base + (index * s) + disp8]
                    ea = regs[ _sibBase ].q + ( regs[ _sibIndex ].q << _sibScale ) + _displacement;
            }
        }
        else if ( 0 == _mod )
        {
            if ( 5 == ( _rm & 7 ) ) // [rip + disp32] RIP-relative addressing. relative to the following instruction
            {
                if ( mode32 )
                    ea = _displacement; // no rip-relative addressing in 32-bit mode
                else
                    ea = rip + _displacement;
            }
            else // [ r/m ]
            {
                assert( ( _rm <= 3 ) || ( _rm >= 6 && _rm <= 11 ) || ( _rm >= 14 && _rm <= 15 ) );
                ea = regs[ _rm ].q;
            }
        }
        else // ( 1 == _mod || ( 2 == _mod ) // [r/m + disp8] or [r/m + disp32]
            ea = regs[ _rm ].q + _displacement;
    }
    else // [ r/m ]
        ea = regs[ _rm ].q;

    if ( 0 != _prefix.segment )
    {
        if ( 0x64 == _prefix.segment )
            ea += sregs[ rfs ].q;
        else if ( 0x65 == _prefix.segment )
            ea += sregs[ rgs ].q;
        else
            unhandled();
    }

    return lower32_address( ea );
} //effective_address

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

    float80_t x64::handle_f80_math_nan( float80_t a, float80_t b )
    {
        ext80 ea = ext80::from_bytes_le( a.get_bytes() );
        ext80 eb = ext80::from_bytes_le( b.get_bytes() );

        if ( ea.is_nan() )
        {
            if ( eb.is_nan() )
            {
                float80_t r;
                if ( ea.signbit() && eb.signbit() )
                {
                    double_to_ieee80( -MY_NAN, r.get_bytes() );
                    return r;
                }
                if ( mode32 )    // an interesting difference between 32 and 64 bit when doing x87 math
                {
                    double_to_ieee80( MY_NAN, r.get_bytes() );
                    return r;
                }
                return a;
            }
            else
                return a;
        }

        assert( eb.is_nan() );
        return b;
    } //handle_f80_math_nan

    inline float80_t ext80_to_float80_t( ext80 er )
    {
        float80_t r;
        er.to_bytes_le( r.get_bytes() );
        return r;
    } //ext80_to_float80_t

#endif //NATIVE_X87_LONG_DOUBLE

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

template <typename T> T x64::handle_math_nan( T a, T b, bool x87 )
{
    if ( my_isnan( a ) )
    {
        if ( my_isnan( b ) )
        {
            if ( signbit( a ) && signbit( b ) )
                return (T) -MY_NAN;
            if ( mode32 && x87 )    // an interesting difference between 32 and 64 bit when math on an x87 (but not sse2)
                return (T) MY_NAN;
            return a;
        }
        else
            return a;
    }

    assert( my_isnan( b ) );
    return b;
} //handle_math_nan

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
        return f80_from_ld( sinl( x.getld() ) );
    #else
        return ext80_to_float80_t( ext80::sin( ext80::from_bytes_le( x.get_bytes() ) ) );
    #endif
} //do_f80_sin

float80_t do_f80_cos( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( cosl( x.getld() ) );
    #else
        return ext80_to_float80_t( ext80::cos( ext80::from_bytes_le( x.get_bytes() ) ) );
    #endif
} //do_f80_cos

float80_t do_f80_tan( float80_t x )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( tanl( x.getld() ) );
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

float80_t x64::do_f80_add( float80_t a, float80_t b )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( do_fadd( a.getld(), b.getld(), true ) );
    #else
        ext80 ea = ext80::from_bytes_le( a.get_bytes() );
        ext80 eb = ext80::from_bytes_le( b.get_bytes() );

        bool ainf = ea.is_inf();
        bool binf = eb.is_inf();

        if ( ainf && binf )
        {
            if ( ea.signbit() == eb.signbit( ) )
                return a;
            float80_t r;
            double_to_ieee80( -MY_NAN, r.get_bytes() );
            return r;
        }

        if ( ea.is_nan() || eb.is_nan() )
            return handle_f80_math_nan( a, b );

        if ( ainf )
            return a;

        if ( binf )
            return b;

        return ext80_to_float80_t( ext80::from_bytes_le( a.get_bytes() ) + ext80::from_bytes_le( b.get_bytes() ) );
    #endif
} //do_f80_add

float80_t x64::do_f80_sub( float80_t a, float80_t b )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( do_fsub( a.getld(), b.getld(), true ) );
    #else
        float80_t r;
        ext80 ea = ext80::from_bytes_le( a.get_bytes() );
        ext80 eb = ext80::from_bytes_le( b.get_bytes() );

        if ( ea.is_inf() && eb.is_inf() )
        {
            if ( ea.signbit() != eb.signbit() )
                return a;
            double_to_ieee80( -MY_NAN, r.get_bytes() );
            return r;
        }

        if ( ea.is_nan() || eb.is_nan() )
            return handle_f80_math_nan( a, b );

        ext80 result = ea - eb;
        result.to_bytes_le( r.get_bytes() );
        if ( result.is_nan() ) // never return -NAN
        {
            double_to_ieee80( MY_NAN, r.get_bytes() );
            return r;
        }
        return r;
    #endif
} //do_f80_sub

float80_t x64::do_f80_mul( float80_t a, float80_t b )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( do_fmul( a.getld(), b.getld(), true ) );
    #else
        ext80 ea = ext80::from_bytes_le( a.get_bytes() );
        ext80 eb = ext80::from_bytes_le( b.get_bytes() );

        if ( ea.is_nan() || eb.is_nan() )
            return handle_f80_math_nan( a, b );

        bool ainf = ea.is_inf();
        bool binf = eb.is_inf();
        bool azero = ea.is_zero();
        bool bzero = eb.is_zero();
        float80_t r;

        if ( ( ainf && bzero ) || ( azero && binf ) )
        {
            double_to_ieee80( -MY_NAN, r.get_bytes() );
            return r;
        }

        if ( ainf || binf )
        {
            double d = set_double_sign( INFINITY, ea.signbit() != eb.signbit() );
            double_to_ieee80( d, r.get_bytes() );
            return r;
        }

        if ( azero || bzero )
        {
            double d = set_double_sign( 0.0, ea.signbit() != eb.signbit() );
            double_to_ieee80( d, r.get_bytes() );
            return r;
        }

        return ext80_to_float80_t( ea * eb );
    #endif
} //do_f80_mul

float80_t x64::do_f80_div( float80_t a, float80_t b )
{
    #if NATIVE_X87_LONG_DOUBLE
        return f80_from_ld( do_fdiv( a.getld(), b.getld(), true ) );
    #else
        ext80 ea = ext80::from_bytes_le( a.get_bytes() );
        ext80 eb = ext80::from_bytes_le( b.get_bytes() );

        if ( ea.is_nan() || eb.is_nan() )
            return handle_f80_math_nan( a, b );

        bool ainf = ea.is_inf();
        bool binf = eb.is_inf();
        bool azero = ea.is_zero();
        bool bzero = eb.is_zero();
        float80_t r;

        if ( ainf && binf )
        {
            double_to_ieee80( -MY_NAN, r.get_bytes() );
            return r;
        }

        if ( azero && bzero )
        {
            double_to_ieee80( -MY_NAN, r.get_bytes() );
            return r;
        }

        if ( ainf )
        {
            double d = set_double_sign( INFINITY, ea.signbit() != eb.signbit() );
            double_to_ieee80( d, r.get_bytes() );
            return r;
        }

        if ( binf || azero )
        {
            double d = set_double_sign( 0.0, ea.signbit() != eb.signbit() );
            double_to_ieee80( d, r.get_bytes() );
            return r;
        }

        return ext80_to_float80_t( ea / eb );
    #endif
} //do_f80_div

template <typename T> T x64::do_fadd( T a, T b, bool x87 )
{
    bool ainf = isinf( a );
    bool binf = isinf( b );

    if ( ainf && binf )
    {
        if ( signbit( a ) == signbit( b ) )
            return a;
        return (T) -MY_NAN;
    }

    if ( my_isnan( a ) || my_isnan( b ) )
        return handle_math_nan( a, b, x87 );

    if ( ainf )
        return a;

    if ( binf )
        return b;

    return a + b;
} //do_fadd

template <typename T> T x64::do_fsub( T a, T b, bool x87 )
{
    if ( isinf( a ) && isinf( b ) )
    {
        if ( signbit( a ) != signbit( b ) )
            return a;
        return (T) -MY_NAN;
    }

    if ( my_isnan( a ) || my_isnan( b ) )
        return handle_math_nan( a, b, x87 );

    T result = a - b;
    if ( my_isnan( result ) ) // never return -NAN
        return (T) MY_NAN;

    return result;
} //do_fsub

template <typename T> T x64::do_fmul( T a, T b, bool x87 )
{
    if ( my_isnan( a ) || my_isnan( b ) )
        return handle_math_nan( a, b, x87 );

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

template <typename T> T x64::do_fdiv( T a, T b, bool x87 )
{
    if ( my_isnan( a ) || my_isnan( b ) )
        return handle_math_nan( a, b, x87 );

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
    uint32_t fcc = compare_floating( a, b );
    assert( fcc < 4 );
    return floating_comparison_results[ predicate & 0x1f ][ fcc ];
} //floating_comparison_true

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

uint64_t x64::run()
{
    uint64_t instruction_count = 0;

    // the constructor only sets the emulator's tracked x87_fpu_control_word; force the real
    // host FPU into that same state now, since library/runtime init (e.g. glibc's long double
    // handling) may have left the actual hardware control word out of sync with it.
    set_x87_control_word( x87_fpu_control_word );

    for ( ;; )
    {
        #ifndef NDEBUG
            _instruction_start = rip; // used by diagnostics and instruction tracing
        #else
            if ( g_State & stateTraceInstructions )
                _instruction_start = rip;
        #endif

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
                        set_rm32z( val );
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
                                    set_rm32z( flip_endian32( regs[ _reg ].d ) );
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
                                set_rm32z( regs[ _reg ].d );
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
                        if ( 0x66 == _prefix.size ) // movlpd xmm1, m64. moves double from m64 to low qword of xmm1 and doesn't touch high qword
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
                        uint8_t op2 = get_rip8();
                        if ( 0 == op2 )
                            { /* do nothing */ }
                        else if ( 0x40 == op2 )
                            rip += 1;
                        else if ( 0x44 == op2 )
                            rip += 2;
                        else if ( 0x80 == op2 )
                            rip += 4;
                        else if ( 0x84 == op2 )
                            rip += 5;
                        else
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
                            xregs[ _reg ].setd( 0, (double) ( _rex.W ? (int64_t) get_rm64() : (int32_t) get_rm32() ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // cvtsi2ss xmm1, r32/m32
                            xregs[ _reg ].setf( 0, (float) ( _rex.W ? (int64_t) get_rm64() : (int32_t) get_rm32() ) );
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x2c: // cvttsd2si r32/r64, xmm1/m64  convert scalar double to signed integer. truncate
                    {
                        decode_rm();
                        if ( 0xf2 == _prefix.sse2_repeat ) // cvttsd2si
                            regs[ _reg ].q = _rex.W ? round_i_from_double<int64_t>( get_rmxdouble( 0 ), ROUNDING_MODE_TRUNCATE ) :
                                                      round_i_from_double<int32_t>( get_rmxdouble( 0 ), ROUNDING_MODE_TRUNCATE );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // cvttss2si
                            regs[ _reg ].q = _rex.W ? round_i_from_double<int64_t>( get_rmxfloat( 0 ), ROUNDING_MODE_TRUNCATE ) :
                                                      round_i_from_double<int32_t>( get_rmxfloat( 0 ), ROUNDING_MODE_TRUNCATE );
                        else
                            unhandled();
                        break;
                    }
                    case 0x2d: // cvtsd2si r32/r64, xmm1/m64  convert scalar double to signed integer. current mxcsr rounding mode
                    {
                        decode_rm();
                        if ( 0xf2 == _prefix.sse2_repeat ) // cvtsd2si
                            regs[ _reg ].q = _rex.W ? round_i_from_double<int64_t>( get_rmxdouble( 0 ), get_mxcsr_rounding_mode() ) :
                                                      round_i_from_double<int32_t>( get_rmxdouble( 0 ), get_mxcsr_rounding_mode() );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // cvtss2si
                            regs[ _reg ].q = _rex.W ? round_i_from_double<int64_t>( get_rmxfloat( 0 ), get_mxcsr_rounding_mode() ) :
                                                      round_i_from_double<int32_t>( get_rmxfloat( 0 ), get_mxcsr_rounding_mode() );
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
                                set_eflags_from_fcc( compare_floating( xregs[ _reg ].getd( 0 ), get_rmxdouble( 0 ) ) );
                            else // ucomiss
                                set_eflags_from_fcc( compare_floating( xregs[ _reg ].getf( 0 ), get_rmxfloat( 0 ) ) );
                        }
                        else
                            unhandled();
                        break;
                    }
                    case 0x2f:
                    {
                        decode_rm();
                        if ( 0x66 == _prefix.size )// comisd xmm1, xmm2/m32  compare low double scalar values and set eflags
                            set_eflags_from_fcc( compare_floating( xregs[ _reg ].getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0 == _prefix.sse2_repeat ) // comiss xmm1, xmm2/m32  compare low float scalar values and set eflags
                            set_eflags_from_fcc( compare_floating( xregs[ _reg ].getf( 0 ), get_rmxfloat( 0 ) ) );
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
                            regs[ _reg ].q = get_rm();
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
                            dst.setd( 0, sqrt( get_rmxdouble( 0 ) ) );
                        else if ( 0xf3 == _prefix.sse2_repeat ) // sqrtss xmm1 / xmm2/m32  sqrt of low float
                            dst.setf( 0, sqrtf( get_rmxfloat( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // sqrtpd xmm1, xmm2/m128  compute sqrt of packed doubles
                        {
                            for ( uint32_t e = 0; e < 2; e++ )
                                dst.setd( e, sqrt( get_rmxdouble( e ) ) );
                        }
                        else if ( 0 == _prefix.sse2_repeat && 0 == _prefix.size ) // sqrtps xmm1, xmm2/m128. compute sqrt of packed singles
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                dst.setf( e, sqrtf( get_rmxfloat( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x52:
                    {
                        decode_rm();
                        if ( 0 != _prefix.size || 0 != _prefix.sse2_repeat )
                            unhandled();
                        if ( 0xf3 == _prefix.sse2_repeat ) // rcpss xmm1, xmm2/m32  compute reciprocal of square root of the float in xmm2/m32 and store result in xmm1
                            xregs[ _reg ].setf( 0, 1.0f / sqrtf( get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.sse2_repeat ) // rcpps xmm1, xmm2/m128  compute reciprocals of the packed floats in xmm2/m128 and store results in xmm1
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
                            xmm1.setd( 0, do_fadd( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // addpd xmm1, xmm2/m128   add packed double values
                        {
                            xmm1.setd( 0, do_fadd( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, do_fadd( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // addss xmm1, xmm2/m64
                            xmm1.setf( 0, do_fadd( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // addps xmm1, xmm2/m128   add packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, do_fadd( xmm1.getf( e ), get_rmxfloat( e ) ) );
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
                            xmm1.setd( 0, do_fmul( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // mulpd xmm1, xmm2/m128   multiply packed double values
                        {
                            xmm1.setd( 0, do_fmul( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, do_fmul( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // mulss xmm1, xmm2/m64
                            xmm1.setf( 0, do_fmul( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // mulps xmm1, xmm2/m128   multiply packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, do_fmul( xmm1.getf( e ), get_rmxfloat( e ) ) );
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
                            xregs[ _reg ].setf( 0, double_to_float( val0 ) );
                            xregs[ _reg ].setf( 1, double_to_float( val1 ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // cvtss2sd xmm1, xmm2/m32   convert scalar float to scalar double
                            xregs[ _reg ].setd( 0, float_to_double( get_rmxfloat( 0 ) ) );
                        else if ( 0xf2 == _prefix.sse2_repeat ) // cvtsd2ss xmm1, xmm2/m32   convert scalar double to scalar float
                            xregs[ _reg ].setf( 0, double_to_float( get_rmxdouble( 0 ) ) );
                        else // cvtps2pd xmm1, xmm2/m64 convert two packed floats in 2 to two packed doubles in 1
                        {
                            float val0 = get_rmxfloat( 0 );
                            float val1 = get_rmxfloat( 1 );
                            xregs[ _reg ].setd( 0, float_to_double( val0 ) );
                            xregs[ _reg ].setd( 1, float_to_double( val1 ) );
                        }
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x5b:
                    {
                        decode_rm();
                        if ( 0 != _prefix.size )
                            unhandled();
                        vec16_t & xmm1 = xregs[ _reg ];
                        if ( 0xf3 == _prefix.sse2_repeat ) // cvttps2dq xmm1, xmm2/m128   convert 4 packed floats to signed dwords using trucation
                        {
                            xmm1.set32( 0, round_i_from_double<int32_t>( get_rmxfloat( 0 ), ROUNDING_MODE_TRUNCATE ) );
                            xmm1.set32( 1, round_i_from_double<int32_t>( get_rmxfloat( 1 ), ROUNDING_MODE_TRUNCATE ) );
                            xmm1.set32( 2, round_i_from_double<int32_t>( get_rmxfloat( 2 ), ROUNDING_MODE_TRUNCATE ) );
                            xmm1.set32( 3, round_i_from_double<int32_t>( get_rmxfloat( 3 ), ROUNDING_MODE_TRUNCATE ) );
                        }
                        else if ( 0 == _prefix.sse2_repeat ) // cvtdq2ps xmm1, xmm2/m128   convert 4 packed signed dwords from xmm2/m128 t 4 packed signed floats in xmm1
                        {
                            xmm1.setf( 0, (float) (int32_t) get_rmx32( 0 ) );
                            xmm1.setf( 1, (float) (int32_t) get_rmx32( 1 ) );
                            xmm1.setf( 2, (float) (int32_t) get_rmx32( 2 ) );
                            xmm1.setf( 3, (float) (int32_t) get_rmx32( 3 ) );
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
                            xmm1.setd( 0, do_fsub( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // subpd xmm1, xmm2/m128   subtract packed double values
                        {
                            xmm1.setd( 0, do_fsub( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, do_fsub( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // subss xmm1, xmm2/m64
                            xmm1.setf( 0, do_fsub( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // subps xmm1, xmm2/m128   subtract packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, do_fsub( xmm1.getf( e ), get_rmxfloat( e ) ) );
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
                            xmm1.setd( 0, do_fmin( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // minpd xmm1, xmm2/m128   minide packed double values
                        {
                            xmm1.setd( 0, do_fmin( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, do_fmin( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // minss xmm1, xmm2/m64
                            xmm1.setf( 0, do_fmin( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // minps xmm1, xmm2/m128   minide packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, do_fmin( xmm1.getf( e ), get_rmxfloat( e ) ) );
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
                            xmm1.setd( 0, do_fdiv( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // divpd xmm1, xmm2/m128   divide packed double values
                        {
                            xmm1.setd( 0, do_fdiv( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, do_fdiv( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // divss xmm1, xmm2/m64
                            xmm1.setf( 0, do_fdiv( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // divps xmm1, xmm2/m128   divide packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, do_fdiv( xmm1.getf( e ), get_rmxfloat( e ) ) );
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
                            xmm1.setd( 0, do_fmax( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                        else if ( 0x66 == _prefix.size ) // maxpd xmm1, xmm2/m128   get max packed double values
                        {
                            xmm1.setd( 0, do_fmax( xmm1.getd( 0 ), get_rmxdouble( 0 ) ) );
                            xmm1.setd( 1, do_fmax( xmm1.getd( 1 ), get_rmxdouble( 1 ) ) );
                        }
                        else if ( 0xf3 == _prefix.sse2_repeat ) // maxss xmm1, xmm2/m64
                            xmm1.setf( 0, do_fmax( xmm1.getf( 0 ), get_rmxfloat( 0 ) ) );
                        else if ( 0 == _prefix.size && 0 == _prefix.sse2_repeat ) // maxps xmm1, xmm2/m128   get max packed float values
                        {
                            for ( uint32_t e = 0; e < 4; e++ )
                                xmm1.setf( e, do_fmax( xmm1.getf( e ), get_rmxfloat( e ) ) );
                        }
                        else
                            unhandled();
                        trace_xreg( _reg );
                        break;
                    }
                    case 0x60: // punpcklbw xmm1, xmm2/m128
                    {
                        decode_rm();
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
                            unhandled(); // mmx not supported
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
                            unhandled(); // mmx not supported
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
                        if ( 0x66 == _prefix.size ) // pshufd xmm, xmm/m128, imm8
                        {
                            uint8_t shift = get_rip8();
                            vec16_t target = xregs[ _rm ];
                            if ( 2 == _reg ) // psrlw right logical
                            {
                                for ( uint32_t x = 0; x < 8; x++ )
                                    target.set16( x, get_rmx16( x ) >> shift );
                            }
                            else if ( 4 == _reg ) // psraw xmm1, imm8 shift signed words
                            {
                                for ( uint32_t x = 0; x < 8; x++ )
                                    target.set16( x, ( (int16_t) get_rmx16( x ) ) >> shift );
                            }
                            else if ( 6 == _reg ) // psllw
                            {
                                for ( uint32_t x = 0; x < 8; x++ )
                                    target.set16( x, get_rmx16( x ) << shift );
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
                                    xregs[ _rm ].set32( x, xregs[ _rm ].get32( x ) >> shift );
                            }
                            else if ( 4 == _reg ) // psrad arithmetic right
                            {
                                for ( uint32_t x = 0; x < 4; x++ )
                                    xregs[ _rm ].set32( x, ( (int32_t) xregs[ _rm ].get32( x ) ) >> shift );
                            }
                            else if ( 6 == _reg ) // pslld xmm1, imm8  shift packed data left logical
                            {
                                for ( uint32_t x = 0; x < 4; x++ )
                                    xregs[ _rm ].set32( x, xregs[ _rm ].get32( x ) << shift );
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
                                shift &= 0x3f;
                                vec16_t & r = xregs[ _rm ];
                                r.set64( 0, r.get64( 0 ) >> shift );
                                r.set64( 1, r.get64( 1 ) >> shift );
                            }
                            else if ( 3 == _reg ) // psrldq xmm1, imm8   shift dquad right logical
                            {
                                vec16_t & r = xregs[ _rm ];
                                if ( shift > 15 )
                                    r.zero();
                                else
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
                                shift &= 0x3f;
                                vec16_t & r = xregs[ _rm ];
                                r.set64( 0, r.get64( 0 ) << shift );
                                r.set64( 1, r.get64( 1 ) << shift );
                            }
                            else if ( 7 == _reg ) // pslldq xmm1, imm8   shift dquad left logical
                            {
                                vec16_t & r = xregs[ _rm ];
                                if ( shift > 15 )
                                    r.zero();
                                else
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
                                set_rm32z( xregs[ _reg ].get32( 0 ) );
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
                            const uint32_t bitSSE2 = 1 << 26;       // sse2. for 32-bit string operations in the emulator, sse2 is about 50% faster realtime and executes about half the instructions.
                            regs[ rdx ].q = bitFPU | bitTSC | bitCX8 | bitCMOV | bitSSE2;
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
                            // Legacy cache/TLB descriptor leaf. AL is the number of times
                            // software must execute CPUID leaf 2 to obtain all descriptors.
                            // Advertise one iteration but no descriptor bytes.
                            regs[ rax ].q = 1;
                            regs[ rbx ].q = 0;
                            regs[ rcx ].q = 0;
                            regs[ rdx ].q = 0;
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
                    case 0xa5: // shld r/m, r, cl   double precision left shift and fill with bits from the top of r
                    {
                        decode_rm();
                        uint8_t count;
                        if ( 0xa5 == op1 )
                            count = regs[ rcx ].b;
                        else
                            count = get_rip8();

                        if ( _rex.W )
                        {
                            count &= 0x3f;
                            if ( 0 == count )
                                break;
                            uint64_t destination = get_rm64();
                            setflag_c( get_bit( destination, 64 - count ) );
                            destination <<= count;
                            destination |= ( regs[ _reg ].q >> ( 64 - count ) );
                            set_rm64( destination );
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            count &= 0xf;
                            if ( 0 == count )
                                break;
                            uint16_t destination = get_rm16();
                            setflag_c( get_bit( destination, 16 - count ) );
                            destination <<= count;
                            destination |= ( regs[ _reg ].w >> ( 16 - count ) );
                            set_rm16( destination );
                        }
                        else
                        {
                            count &= 0x1f;
                            if ( 0 == count )
                                break;
                            uint32_t destination = get_rm32();
                            setflag_c( get_bit( destination, 32 - count ) );
                            destination <<= count;
                            destination |= ( regs[ _reg ].d >> ( 32 - count ) );
                            set_rm32( destination );
                        }
                        break;
                    }
                    case 0xab: // bts r/m, r 16/32/64 bit test and set
                    {
                        op_btX( op1 );
                        break;
                    }
                    case 0xac: // shrd r/m, r, imm8   double precision right shift and fill with bits from the top of r
                    case 0xad: // shrd r/m, r, cl   double precision right shift and fill with bits from the top of r
                    {
                        decode_rm();
                        uint8_t count;
                        if ( 0xad == op1 )
                            count = regs[ rcx ].b;
                        else
                            count = get_rip8();

                        if ( _rex.W )
                        {
                            count &= 0x3f;
                            if ( 0 == count )
                                break;
                            uint64_t destination = get_rm64();
                            setflag_c( get_bit( destination, count - 1 ) );
                            destination >>= count;
                            destination |= ( regs[ _reg ].q << ( 64 - count ) );
                            set_rm64( destination );
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            count &= 0xf;
                            if ( 0 == count )
                                break;
                            uint16_t destination = get_rm16();
                            setflag_c( get_bit( destination, count - 1 ) );
                            destination >>= count;
                            destination |= ( regs[ _reg ].w << ( 16 - count ) );
                            set_rm16( destination );
                        }
                        else
                        {
                            count &= 0x1f;
                            if ( 0 == count )
                                break;
                            uint32_t destination = get_rm32();
                            setflag_c( get_bit( destination, count - 1 ) );
                            destination >>= count;
                            destination |= ( regs[ _reg ].d << ( 32 - count ) );
                            set_rm32( destination );
                        }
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
                            if ( 2 == _reg )
                                mxcsr = get_rm32();
                            else if ( 3 == _reg )
                                set_rm32( mxcsr );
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
                        if ( val == regs[ rax ].b )
                        {
                            setflag_z( true );
                            set_rm8( get_reg8() );
                        }
                        else
                        {
                            setflag_z( false );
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
                            if ( val == regs[ rax ].q )
                            {
                                setflag_z( true );
                                set_rm64( regs[ _reg ].q );
                            }
                            else
                            {
                                setflag_z( false );
                                regs[ rax ].q = val;
                            }
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            uint16_t val = get_rm16();
                            if ( val == regs[ rax ].w )
                            {
                                setflag_z( true );
                                set_rm16( regs[ _reg ].w );
                            }
                            else
                            {
                                setflag_z( false );
                                regs[ rax ].w = val;
                            }
                        }
                        else
                        {
                            uint32_t val = get_rm32();
                            if ( val == regs[ rax ].d )
                            {
                                setflag_z( true );
                                set_rm32( regs[ _reg ].d );
                            }
                            else
                            {
                                setflag_z( false );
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
                        set_rm8( get_rm8() + val );
                        break;
                    }
                    case 0xc1: // xadd r/m, r  16/32/64
                    {
                        decode_rm();
                        if ( _rex.W )
                        {
                            uint64_t val = regs[ _reg ].q;
                            regs[ _reg ].q = get_rm64();
                            set_rm64( get_rm64() + val );
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            uint16_t val = regs[ _reg ].w;
                            regs[ _reg ].w = get_rm16();
                            set_rm16( get_rm16() + val );
                        }
                        else
                        {
                            uint32_t val = regs[ _reg ].d;
                            regs[ _reg ].q = get_rm32();
                            set_rm32( get_rm32() + val );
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
                                    regs[ rax ].d = lo;
                                    regs[ rdx ].d = hi;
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
                        if ( 0x66 == _prefix.size )
                            set_rm64( xregs[ _reg ].get64( 0 ) );
                        else
                            unhandled();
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
                    case 0xd8: // psubsub xmm1, xmm2/m128 subtract unsigned bytes and saturate result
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
                    case 0xd9: // psubsuw xmm1, xmm2/m128 subtract unsigned words and saturate result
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
                    case 0xe5: // pmulhuw xmm1, xmm2/m128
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
                            xregs[ _reg ].set32( 0, round_i_from_double<int32_t>( val0, ROUNDING_MODE_TRUNCATE ) );
                            xregs[ _reg ].set32( 1, round_i_from_double<int32_t>( val1, ROUNDING_MODE_TRUNCATE ) );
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
            case 0x2e: { break; } // prefix for CS or branch not taken prediction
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
            case 0x3e: { break; } // prefix for DS or branch prediction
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
                            setflag_o( 0x8000 == val );
                            regs[ reg ].w = val;
                        }
                        else
                        {
                            uint32_t val = 1 + regs[ reg ].d;
                            set_PSZ( val );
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
                            setflag_o( 0x7fff == val );
                            regs[ reg ].w = val;
                        }
                        else
                        {
                            uint32_t val = regs[ reg ].d - 1;
                            set_PSZ( val );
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
                if ( 0x66 == _prefix.size )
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
                    int64_t resultHigh = 0;
                    uint64_t resultLow = CMultiply128::mul_s64_s64( (int64_t) get_rm64(), (int64_t) (int32_t) get_rip32(), &resultHigh );
                    regs[ _reg ].q = resultLow;
                    int64_t expectedHigh = ( (int64_t) resultLow < 0 ) ? -1 : 0;
                    setflag_CO( resultHigh != expectedHigh ); // SF/ZF/AF/PF undefined
                }
                else if ( 0x66 == _prefix.size ) // 16-bit: imm16
                {
                    int32_t result32 = (int32_t) (int16_t) get_rm16() * (int32_t) (int16_t) get_rip16();
                    uint16_t result16 = (uint16_t) result32;
                    regs[ _reg ].q = ( regs[ _reg ].q & ~ (uint64_t) 0xffff ) | result16;
                    setflag_CO( result32 != (int32_t) (int16_t) result16 ); // SF/ZF/AF/PF undefined
                }
                else // 32-bit: imm32
                {
                    int64_t result64 = (int64_t) (int32_t) get_rm32() * (int64_t) (int32_t) get_rip32();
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
                        set_rm32z( val );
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
                        set_rm32z( val );
                }
                break;
            }
            case 0x84: // test r/m8, r8
            {
                decode_rm();
                set_PSZ( (uint8_t) ( get_rm8() & get_reg8() ) );
                reset_CO();
                break;
            }
            case 0x85: // test r/m, reg
            {
                decode_rm();
                if ( _rex.W )
                    set_PSZ( get_rm64() & regs[ _reg ].q );
                else if ( 0x66 == _prefix.size )
                    set_PSZ( (uint16_t) ( get_rm16() & regs[ _reg ].w ) );
                else
                    set_PSZ( get_rm32() & regs[ _reg ].d );
                reset_CO();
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
                    set_rm32z( regs[ _reg ].d );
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

                if ( _rex.W )
                    set_rm64( val );
                else if ( 0x66 == _prefix.size )
                    set_rm16( val );
                else
                    set_rm32( val );
                break;
            }
            case 0x8d: // lea
            {
                decode_rm();
                if ( _rex.W )
                    regs[ _reg ].q = effective_address();
                else if ( 0x66 == _prefix.size )
                    regs[ _reg ].q = 0xffff & effective_address();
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
                    if ( 0x66 == _prefix.size )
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
            case 0x90: { break; } // nop exch ax, ax
            case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: // xchg ax, r  (widths 16, 32, 64)
            {
                _rm = op & 0xf;
                if ( 0 != _prefix.rex )
                {
                    decode_rex();
                    if ( _rex.W )
                        do_swap( regs[ rax ].q, regs[ _rm ].q ); // can use swap here because the full q is updated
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
                if ( 0x66 == _prefix.size )
                    unhandled();
                else
                    push( rflags & 0xffff );
                break;
            }
            case 0x9d: // popf
            {
                rflags = pop();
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
                    while ( 0 != ( mode32 ? regs[ rcx ].d : regs[ rcx ].q ) )
                    {
                        op_movs( width );
                        if ( mode32 )
                            regs[ rcx ].d--;
                        else
                            regs[ rcx ].q--;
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
                    while ( 0 != ( mode32 ? regs[ rcx ].d : regs[ rcx ].q ) )
                    {
                        op_cmps( width );
                        if ( mode32 )
                            regs[ rcx ].d--;
                        else
                            regs[ rcx ].q--;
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
                    while ( 0 != ( mode32 ? regs[ rcx ].d : regs[ rcx ].q ) )
                    {
                        op_stos( width );
                        if ( mode32 )
                            regs[ rcx ].d--;
                        else
                            regs[ rcx ].q--;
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
                    while ( 0 != ( mode32 ? regs[ rcx ].d : regs[ rcx ].q ) )
                    {
                        op_lods( width );
                        if ( mode32 )
                            regs[ rcx ].d--;
                        else
                            regs[ rcx ].q--;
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
                    while ( 0 != ( mode32 ? regs[ rcx ].d : regs[ rcx ].q ) )
                    {
                        op_scas( width );

                        if ( mode32 )
                            regs[ rcx ].d--;
                        else
                            regs[ rcx ].q--;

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
                    set_rm32z( val );
                }
                break;
            }
            case 0xc2: // ret imm16
            {
                uint16_t imm16 = get_rip16();
                rip = pop();
                regs[ rsp ].q += imm16;
                break;
            }
            case 0xc3: // ret
            {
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
                        if ( check_condition( condition ) ) set_rm32z( original + regs[ vreg ].d );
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
                    set_rm32z( get_rip32() );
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
                    set_rm32z( val );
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
                    break;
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
                    set_rm32z( val );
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
                    set_x87_status_compare( compare_f80_floating( peek_fp( 0 ), peek_fp( offset ) ) );
                else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fcomp st(0), st(i)
                {
                    set_x87_status_compare( compare_f80_floating( peek_fp( 0 ), peek_fp( offset ) ) );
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
                        poke_fp( 0, do_f80_add( peek_fp( 0 ), f80_from_f( get_rmfloat() ) ) );
                    else if ( 1 == _reg ) // fmul m32fp
                        poke_fp( 0, do_f80_mul( peek_fp( 0 ), f80_from_f( get_rmfloat() ) ) );
                    else if ( 2 == _reg ) // fcom m32fp
                        set_x87_status_compare( compare_f80_floating( peek_fp( 0 ), f80_from_f( get_rmfloat() ) ) );
                    else if ( 3 == _reg ) // fcomp m32fp
                        set_x87_status_compare( compare_f80_floating( pop_fp(), f80_from_f( get_rmfloat() ) ) );
                    else if ( 4 == _reg ) // fsub m32fp
                        poke_fp( 0, do_f80_sub( peek_fp( 0 ), f80_from_f( get_rmfloat() ) ) );
                    else if ( 5 == _reg ) // fsubr m32fp
                        poke_fp( 0, do_f80_sub( f80_from_f( get_rmfloat() ), peek_fp( 0 ) ) );
                    else if ( 6 == _reg ) // fdiv m32fp
                        poke_fp( 0, do_f80_div( peek_fp( 0 ), f80_from_f( get_rmfloat() ) ) );
                    else if ( 7 == _reg ) // fdivr m32fp
                        poke_fp( 0, do_f80_div( f80_from_f( get_rmfloat() ), peek_fp( 0 ) ) );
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
                {
                    float80_t tmp = peek_fp( 0 );
                    poke_fp( 0, peek_fp( offset ) );
                    poke_fp( offset, tmp );
                }
                else if ( 0xd0 == op1 ) // fnop
                    {}
                else if ( 0xe0 == op1 ) // fchs
                    poke_fp( 0, do_f80_chs( peek_fp( 0 ) ) );
                else if ( 0xe1 == op1 ) // fabs
                    poke_fp( 0, do_f80_fabs( peek_fp( 0 ) ) );
                else if ( 0xe4 == op1 ) // ftst
                    set_x87_status_compare( compare_f80_floating( peek_fp( 0 ), f80_from_f( 0.0 ) ) );
                else if ( 0xe5 == op1 ) // fxam
                {
                    float80_t f = peek_fp( 0 );
                    if ( do_f80_isnan( f ) )
                        set_x87_status_c320( false, false, true );
                    else if ( do_f80_isinf( f ) )
                        set_x87_status_c320( false, true, true );
                    else if ( do_f80_iszero( f ) )
                        set_x87_status_c320( true, false, false );
                    else // normal number
                        set_x87_status_c320( false, true, false );

                    set_x87_status_c1( do_f80_signbit( f ) );
                }
                else if ( op1 >= 0xe8 && op1 <= 0xee ) // load one of various constants
                    push_fp( float_d9_e8_constants[ offset ] );
                else if ( 0xf0 == op1 ) // f2xm1 -- compute 2 to the x minus 1
                    poke_fp( 0, do_f80_sub( do_f80_pow( f80_from_d( 2.0 ), peek_fp( 0 ) ), f80_from_d( 1.0 ) ) );
                else if ( 0xf1 == op1 ) // fyl2x
                {
                    float80_t top = pop_fp();
                    poke_fp( 0, do_f80_mul( peek_fp( 0 ), do_f80_log2( top ) ) );
                }
                else if ( 0xf2 == op1 ) // fptan
                {
                    set_x87_status_c2( false );
                    poke_fp( 0, do_f80_tan( peek_fp( 0 ) ) );
                    push_fp( 1.0L );
                }
                else if ( 0xf3 == op1 ) // fpatan. replace st(1) with arctan(st(1)/st(0)). must use atan2() (not atan()) to get the correct quadrant
                {
                    poke_fp( 1, do_f80_atan2( peek_fp( 1 ), peek_fp( 0 ) ) );
                    pop_fp();
                }
                else if ( 0xf4 == op1 ) // fxtract extract exponent and significand
                {
                    float80_t top = peek_fp( 0 );
                    int exponent;
                    float80_t significand = do_f80_frexp( top, &exponent );
                    float80_t f80_exponent;
                    double_to_ieee80( (double) exponent, f80_exponent.get_bytes() );
                    poke_fp( 0, f80_exponent );
                    push_fp( significand );
                }
                else if ( 0xf5 == op1 ) // fprem1  ieee partial remainder; round() not trunc() for Q
                {
                    float80_t d0 = peek_fp( 0 );
                    float80_t d1 = peek_fp( 1 );
                    float80_t Q = do_f80_round( do_f80_div( d0, d1 ), 0 );
                    float80_t remainder = do_f80_sub( d0, do_f80_mul( Q, d1 ) );

                    // to do set c0, c3, c1 to be least significant bits of Q: q2, q1, q0
                    set_x87_status_c2( false );
                    poke_fp( 0, remainder );
                }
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
                {
                    float80_t d0 = peek_fp( 0 );
                    float80_t d1 = peek_fp( 1 );
                    float80_t Q = do_f80_trunc( do_f80_div( d0, d1 ) );
                    float80_t remainder = do_f80_sub( d0, do_f80_mul( Q, d1 ) );
                    if ( ( g_State & stateTraceInstructions ) && tracer.IsEnabled() )
                        tracer.Trace( "remainder %lf = d0 (%.20lf) - ( Q (%.20lf) * d1 (%.20lf) )\n", remainder.getd(), d0.getd(), Q.getd(), d1.getd() );

                    // to do: set c0, c3, c1 to be least significant bits of Q: q2, q1, q0
                    set_x87_status_c2( false ); // we always complete the remainder calculation
                    poke_fp( 0, remainder );
                }
                else if ( 0xf9 == op1 ) // fyl2xp1    replace st(1) with st(1) * log2( st(0) + 1.0 ) and pop
                {
                    float80_t top = pop_fp();
                    poke_fp( 0, do_f80_mul( peek_fp( 0 ), do_f80_log2( do_f80_add( top, f80_from_d( 1.0 ) ) ) ) );
                }
                else if ( 0xfa == op1 ) // fsqrt
                    poke_fp( 0, do_f80_sqrt( peek_fp( 0 ) ) );
                else if ( 0xfb == op1 ) // fsincos
                {
                    float80_t top = peek_fp( 0 );
                    poke_fp( 0, do_f80_sin( top ) );
                    push_fp( do_f80_cos( top ) );
                }
                else if ( 0xfc == op1 ) // frndint. round st(0) to an integer
                    poke_fp( 0, do_f80_round( peek_fp( 0 ), x87_fpu_control_word & 0xc00 ) );
                else if ( 0xfd == op1 ) // fscale
                    poke_fp( 0, do_f80_ldexp( peek_fp( 0 ), (int) do_f80_trunc( peek_fp( 1 ) ).getd() ) ); // in the range of -16382..16384, so using double is OK
                else if ( 0xfe == op1 ) // fsin
                    poke_fp( 0, do_f80_sin( peek_fp( 0 ) ) );
                else if ( 0xff == op1 ) // fcos
                    poke_fp( 0, do_f80_cos( peek_fp( 0 ) ) );
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fld m32fp. pushes m32fp onto the fpu register stack
                        push_fp( float_to_double( getfloat( effective_address() ) ) );
                    else if ( 2 == _reg ) // fst m32fp copy st to m32fp
                        set_rmfloat( peek_fp( 0 ).getf() );
                    else if ( 3 == _reg ) // fstp m32fp copy st to m32fp and pop register stack
                        set_rmfloat( pop_fp().getf() );
                    else if ( 4 == _reg ) // fnldenv m14/28byte  loads fpu status info from memory
                    {
                        // 32-bit protected-mode format packs each 16-bit field into its own 4-byte
                        // slot: control word at +0, status word at +4, tag word at +8 (upper 16 bits
                        // of each slot are reserved). Must match the layout used by fnstenv below and
                        // by fsave/frstor, since real code (e.g. glibc's fegetenv/fesetenv) reads and
                        // writes these offsets directly rather than round-tripping only through this
                        // emulator's own fnstenv/fldenv pair.
                        uint64_t ea = effective_address();
                        x87_fpu_control_word = (uint16_t) getui32( ea + 0 );
                        x87_fpu_status_word = (uint16_t) getui32( ea + 4 );
                        set_x87_control_word( x87_fpu_control_word );
                    }
                    else if ( 5 == _reg ) // fldcw  load fpu control word from m2byte
                    {
                        x87_fpu_control_word = get_rm16();
                        set_x87_control_word( x87_fpu_control_word );
                    }
                    else if ( 6 == _reg ) // fnstenv m14/28byte  stores fpu status info in memory
                    {
                        uint64_t ea = effective_address();
                        setui32( ea + 0, x87_fpu_control_word );
                        setui32( ea + 4, x87_fpu_status_word );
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
                    set_x87_status_compare( compare_f80_floating( f0, f1 ) );
                }
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fiadd m32int  add m32int to st(0) and store in st(0)
                        poke_fp( 0, do_f80_add( f80_from_d( (double) (int32_t) get_rm32() ), peek_fp( 0 ) ) );
                    else if ( 1 == _reg ) // fimul m32int  multiply st(0) by m32int and store in st(0)
                        poke_fp( 0, do_f80_mul( f80_from_d( (double) (int32_t) get_rm32() ), peek_fp( 0 ) ) );
                    else if ( 2 == _reg ) // ficom m32int  compare st(0) with m32int
                        set_x87_status_compare( compare_f80_floating( peek_fp( 0 ), f80_from_d( (double) (int32_t) get_rm32() ) ) );
                    else if ( 3 == _reg ) // ficomp m32int  compare st(0) with m32int and pop
                        set_x87_status_compare( compare_f80_floating( pop_fp(), f80_from_d( (double) (int32_t) get_rm32() ) ) );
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
                    set_eflags_from_fcc( compare_f80_floating( peek_fp( 0 ), peek_fp( offset ) ) );
                else if ( op1 >= 0xf0 && op1 <= 0xf7 ) // fcomi st, st(i)  compare st(0) with st(i) and set status flags
                    set_eflags_from_fcc( compare_f80_floating( peek_fp( 0 ), peek_fp( offset ) ) );
                else if ( 0xe2 == op1 ) // fnclex  clear fpu exception flags
                    x87_fpu_status_word &= ~0x80ff; // clear exception flags and busy bit
                else if ( 0xe3 == op1 ) // finit
                {
                    x87_fpu_control_word = 0x37f;
                    set_x87_control_word( x87_fpu_control_word );
                    x87_fpu_status_word = 0;
                    fp_sp = 0;
                }
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fild m32int
                        push_fp( (double) (int32_t) get_rm32() );
                    else if ( 1 == _reg ) // fisttp m32int
                        set_rm32( round_i_from_double<int32_t>( pop_fp().getd(), ROUNDING_MODE_TRUNCATE ) );
                    else if ( 2 == _reg ) // fstp m32int   store st(0) in m32int
                        set_rm32( round_i_from_double<int32_t>( peek_fp( 0 ).getd(), get_x87_rounding_mode() ) );
                    else if ( 3 == _reg ) // fistp m32int
                        set_rm32( round_i_from_double<int32_t>( pop_fp().getd(), get_x87_rounding_mode() ) );
                    else if ( 4 == _reg ) // nop, clear exceptions, init fp unit
                    {
                        x87_fpu_control_word = 0x37f;
                        set_x87_control_word( x87_fpu_control_word );
                        x87_fpu_status_word = 0;
                    }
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
                        unhandled(); // note that _reg 6 is invalid/reserved for this opcode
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
                        poke_fp( 0, do_f80_add( peek_fp( 0 ), f80_from_d( get_rmdouble() ) ) );
                    else if ( 1 == _reg ) // fmul m64fp
                        poke_fp( 0, do_f80_mul( peek_fp( 0 ), f80_from_d( get_rmdouble() ) ) );
                    else if ( 2 == _reg ) // fcom m64fp
                        set_x87_status_compare( compare_f80_floating( peek_fp( 0 ), f80_from_d( get_rmdouble() ) ) );
                    else if ( 3 == _reg ) // fcomp m64fp
                        set_x87_status_compare( compare_f80_floating( pop_fp(), f80_from_d( get_rmdouble() ) ) );
                    else if ( 4 == _reg ) // fsub m64fp
                        poke_fp( 0, do_f80_sub( peek_fp( 0 ), f80_from_d( get_rmdouble() ) ) );
                    else if ( 5 == _reg ) // fsubr m64fp
                        poke_fp( 0, do_f80_sub( f80_from_d( get_rmdouble() ), peek_fp( 0 ) ) );
                    else if ( 6 == _reg ) // fdiv m64fp
                        poke_fp( 0, do_f80_div( peek_fp( 0 ), f80_from_d( get_rmdouble() ) ) );
                    else if ( 7 == _reg ) // fdivr m64fp
                        poke_fp( 0, do_f80_div( f80_from_d( get_rmdouble() ), peek_fp( 0 ) ) );
                    else
                        unhandled();
                }
                break;
            }
            case 0xdd:
            {
                uint8_t op1 = get_rip8();
                uint8_t offset = op1 & 7;
                if ( op1 >= 0xc0 && op1 <= 0xc7 ) // ffree st(i)  mark register as empty (tag word not tracked; no-op)
                    ;
                else if ( op1 >= 0xd0 && op1 <= 0xd7 ) // fst st(i)
                    poke_fp( offset, peek_fp( 0 ) );
                else if ( op1 >= 0xd8 && op1 <= 0xdf ) // fstp st(i)
                {
                    poke_fp( offset, peek_fp( 0 ) );
                    pop_fp();
                }
                else if ( op1 >= 0xe0 && op1 <= 0xe7 ) // fucom st(i).  compare st(0) with st(i)
                    set_x87_status_compare( compare_f80_floating( peek_fp( 0 ), peek_fp( offset ) ) );
                else if ( op1 >= 0xe8 && op1 <= 0xef ) // fucomp st(i).  compare st(0) with st(i) and pop
                {
                    set_x87_status_compare( compare_f80_floating( peek_fp( 0 ), peek_fp( offset ) ) );
                    pop_fp();
                }
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fld m64fp. convert then push double on the fp stack
                        push_fp( get_rmdouble() );
                    else if ( 1 == _reg ) // fisttp m64int
                    {
                        int64_t i64 = 0;
                        ieee80_to_int64( pop_fp().get_bytes(), & i64, (i80_round_mode) ROUNDING_MODE_TRUNCATE );
                        set_rm64( i64 );
                    }
                    else if ( 2 == _reg ) // fst m64fp  copy st(0) to m64fp
                        set_rmdouble( peek_fp( 0 ).getd() );
                    else if ( 3 == _reg ) // fstp m64fp  copy st(0) to m64fp and pop register stack
                        set_rmdouble( pop_fp().getd() );
                    else if ( 4 == _reg ) // frstor m108byte  restore fpu state
                    {
                        uint64_t ea = effective_address();
                        x87_fpu_control_word = (uint16_t) getui32( ea + 0 );
                        uint32_t sw = getui32( ea + 4 );
                        x87_fpu_status_word = (uint16_t) sw;
                        fp_sp = ( sw >> 11 ) & 7;
                        set_x87_control_word( x87_fpu_control_word );
                        for ( int i = 0; i < 8; i++ )
                            memcpy( fregs[ i ].get_bytes(), getmem( ea + 28 + i * 10 ), 10 );
                    }
                    else if ( 6 == _reg ) // fsave m108byte  save fpu state then reinitialize
                    {
                        uint64_t ea = effective_address();
                        setui32( ea + 0,  x87_fpu_control_word );
                        setui32( ea + 4,  ( x87_fpu_status_word & ~0x3800u ) | ( (uint32_t)( fp_sp & 7 ) << 11 ) );
                        setui32( ea + 8,  0 ); // tag word not tracked; assume all valid
                        setui32( ea + 12, 0 ); // FPU instruction pointer
                        setui32( ea + 16, 0 ); // FPU CS selector / last opcode
                        setui32( ea + 20, 0 ); // FPU data pointer
                        setui32( ea + 24, 0 ); // FPU data segment
                        for ( int i = 0; i < 8; i++ )
                            memcpy( getmem( ea + 28 + i * 10 ), fregs[ i ].get_bytes(), 10 );
                        x87_fpu_control_word = 0x37f;
                        set_x87_control_word( x87_fpu_control_word );
                        x87_fpu_status_word = 0;
                        fp_sp = 0;
                    }
                    else if ( 7 == _reg ) // fstsw m2byte
                        set_rm16( x87_fpu_status_word );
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
                else if ( 0xd9 == op1 ) // fcompp  compare st(0) with st(1) and pop register stack twice
                {
                    set_x87_status_compare( compare_f80_floating( peek_fp( 0 ), peek_fp( 1 ) ) );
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
                else
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fiadd m16int
                        poke_fp( 0, do_f80_add( peek_fp( 0 ), f80_from_d( (double) (int16_t) get_rm16() ) ) );
                    else if ( 1 == _reg ) // fimul m16int
                        poke_fp( 0, do_f80_mul( peek_fp( 0 ), f80_from_d((double) (int16_t) get_rm16() ) ) );
                    else if ( 2 == _reg ) // ficom m16int  compare st(0) with m16int
                        set_x87_status_compare( compare_f80_floating( peek_fp( 0 ), f80_from_d( (double) (int16_t) get_rm16() ) ) );
                    else if ( 3 == _reg ) // ficomp m16int  compare st(0) with m16int and pop
                        set_x87_status_compare( compare_f80_floating( pop_fp(), f80_from_d( (double) (int16_t) get_rm16() ) ) );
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
                    set_eflags_from_fcc( compare_f80_floating( peek_fp( 0 ), peek_fp( offset ) ) );
                    pop_fp();
                }
                else if ( 0xe0 == op1 ) // fnstsw ax
                {
                    update_x87_status_top();
                    regs[ rax ].w = x87_fpu_status_word;
                }
                else if ( 0 == _prefix.sse2_repeat )
                {
                    rip--;
                    decode_rm();
                    if ( 0 == _reg ) // fild m64int
                        push_fp( (double) (int16_t) get_rm16() );
                    else if ( 1 == _reg ) // fisttp m16int
                        set_rm16( round_i_from_double<int16_t>( pop_fp().getd(), ROUNDING_MODE_TRUNCATE ) );
                    else if ( 2 == _reg ) // fistp m16int   store st(0) in m16int
                        set_rm16( round_i_from_double<int16_t>( peek_fp( 0 ).getd(), get_x87_rounding_mode() ) );
                    else if ( 3 == _reg ) // fistp m16int   store st(0) in m16int and pop register stack
                        set_rm16( round_i_from_double<int16_t>( pop_fp().getd(), get_x87_rounding_mode() ) );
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
                    {
                        float80_t f = pop_fp();
                        int64_t val = 0;
                        ieee80_to_int64( f.get_bytes(), &val, (i80_round_mode) get_x87_rounding_mode() );
                        uint8_t * p = (uint8_t *) getmem( effective_address() );
                        memset( p, 0, 10 );
                        if ( val < 0 )
                        {
                            p[9] = 0x80;
                            val = -val;
                        }
                        for ( int b = 0; b <= 8; b++ )
                        {
                            p[b] = (uint8_t) ( ( val % 10 ) | ( ( ( val / 10 ) % 10 ) << 4 ) );
                            val /= 100;
                        }
                    }
                    else if ( 7 == _reg ) // fistp m64int store st(0) as an m64int and pop fp stack
                    {
                        float80_t f = pop_fp();
                        int64_t i = 0;
                        ieee80_to_int64( f.get_bytes(), &i, (i80_round_mode) get_x87_rounding_mode() );
                        set_rm64( i );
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
                    regs[ rcx ].d--;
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
                        setflag_o( 0x8000000000000000ULL == val );
                        set_PSZ( result );
                        set_rm64( result );
                    }
                    else if ( 0x66 == _prefix.size )
                    {
                        uint16_t val = get_rm16();
                        setflag_c( 0 != val );
                        uint16_t result = (uint16_t) ( 0 - val );
                        setflag_o( 0x8000 == val );
                        set_PSZ( result );
                        set_rm16( result );
                    }
                    else
                    {
                        uint32_t val = get_rm32();
                        setflag_c( 0 != val );
                        uint32_t result = 0 - val;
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
                        setflag_o( 0x80 == *pdst );
                        break;
                    }
                    case 1: // dec r/m8
                    {
                        uint8_t * pdst = get_rm_ptr8();
                        *pdst = *pdst - 1;
                        set_PSZ( *pdst );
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
                            setflag_o( val == ( 1ull << 63 ) );
                            set_rm64( val );
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            uint16_t val = 1 + get_rm16();
                            set_PSZ( val );
                            setflag_o( val == ( 1u << 15 ) );
                            set_rm16( val );
                        }
                        else
                        {
                            uint32_t val = 1 + get_rm32();
                            set_PSZ( val );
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
                            setflag_o( val == ( ( 1ull << 63 ) - 1 ) );
                            set_rm64( val );
                        }
                        else if ( 0x66 == _prefix.size )
                        {
                            uint16_t val = get_rm16() - 1;
                            set_PSZ( val );
                            setflag_o( val == ( ( 1u << 15 ) - 1 ) );
                            set_rm16( val );
                        }
                        else
                        {
                            uint32_t val = get_rm32() - 1;
                            set_PSZ( val );
                            setflag_o( val == ( ( 1u << 31 ) - 1 ) );
                            set_rm32( val );
                        }
                        break;
                    }
                    case 2: // call
                    {
                        uint64_t target = mode32 ? get_rm32() : get_rm64();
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
                        if ( 0x66 == _prefix.size )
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
                printf( "default unhandled opcode %#x. rip (which advanced) is currently at %#llx\n", op, rip );
                unhandled();
            }
        } //switch
    } //for

    return instruction_count;
} //run
