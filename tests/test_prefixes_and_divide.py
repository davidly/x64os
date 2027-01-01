"""Check segment prefixes that have no effect, pushf and popf, and 64-bit divides."""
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
static int failures;
static void check( int ok, const char * what ) { if ( !ok ) { failures++; printf( "failed: %s\n", what ); } }

#ifdef __x86_64__
    #define XOR "xorq"
    #define SP "(%%rsp)"
#else
    #define XOR "xorl"
    #define SP "(%%esp)"
#endif

/* es, cs, ss, and ds, with other prefixes on either side. the instructions have different lengths if the operand size is lost */
#define PREFIX( code ) \
    { \
        unsigned long r = 0x11111111; \
        __asm__ volatile( ".byte 0x66, " code ", 0xb8, 0x34, 0x12" : "+a"( r ) ); \
        check( 0x11111234 == r, "66 " code " mov ax, 0x1234" ); \
        r = 0x11111111; \
        __asm__ volatile( ".byte " code ", 0x66, 0xb8, 0x34, 0x12" : "+a"( r ) ); \
        check( 0x11111234 == r, code " 66 mov ax, 0x1234" ); \
        uint32_t from = 0x89abcdef, to = 0; \
        __asm__ volatile( ".byte " code "\n movl (%1), %0" : "=a"( to ) : "b"( &from ), "m"( from ) ); \
        check( to == from, code " load" ); \
        char source[ 8 ] = "abcdefg", target[ 8 ] = { 0 }; \
        void * s = source, * d = target; \
        unsigned long count = 5; \
        __asm__ volatile( "cld\n .byte 0xf3, " code ", 0xa4" : "+S"( s ), "+D"( d ), "+c"( count ) :: "memory" ); \
        check( 0 == count && 0 == strcmp( target, "abcde" ), "f3 " code " movsb" ); \
        r = 1; \
        __asm__ volatile( ".byte 0x66, " code ", 0x0f, 0x1f, 0x84, 0, 0, 0, 0, 0\n .byte " code ", 0x74, 2\n .byte 0xb0, 2" : "+a"( r ) :: "cc" ); \
        check( 1 == r || 2 == r, code " nop and jz" ); \
    }

static unsigned long flags( void )
{
    unsigned long f;
    __asm__ volatile( "pushf\n pop %0" : "=r"( f ) );
    return f;
}

static void stack_flags( void )
{
    unsigned long before, after;
    __asm__ volatile( "pushf\n pushf\n " XOR " $0x200000, " SP "\n popf\n pushf\n pop %0\n pop %1" : "=r"( after ), "=r"( before ) :: "cc" );
    check( 0x200000 == ( before ^ after ), "the cpuid flag can be changed" );
    check( 2 == ( after & 2 ), "bit 1 is always set" );
    check( 0 == ( after & 0x30000 ), "RF and VM are never stored" );

    /* interrupts stay as they are, and IOPL can't change */
    __asm__ volatile( "pushf\n " XOR " $0x3200, " SP "\n popf\n pushf\n pop %0" : "=r"( after ) :: "cc" );
    check( ( before & 0x3200 ) == ( after & 0x3200 ), "popf leaves privileged flags alone" );

    uint16_t f16 = 0;
    unsigned long depth = 1;
    __asm__ volatile( "mov %%" XSP ", %1\n cmp %%eax, %%eax\n stc\n pushfw\n popw %0\n sub %%" XSP ", %1" : "=&r"( f16 ), "=&r"( depth ) :: "cc" );
    check( 0x43 == ( f16 & 0x843 ), "pushfw" );
    check( 0 == depth, "pushfw stores 2 bytes" );
    __asm__ volatile( "pushw $0x8d7\n popfw\n pushf\n pop %0" : "=r"( after ) :: "cc" );
    check( 0x8d5 == ( after & 0x8d5 ), "popfw" );
    check( 0x200000 == ( ( before ^ after ) & 0x200000 ), "popfw leaves the high half alone" );
    __asm__ volatile( "pushf\n " XOR " $0x200000, " SP "\n popf" ::: "cc" );
    check( 0 == ( ( before ^ flags() ) & 0x200000 ), "the cpuid flag changes back" );
}

#ifdef __x86_64__
typedef unsigned __int128 u128;
typedef __int128 s128;
static void divide( void )
{
    static const uint64_t v[] = { 0, 1, 2, 3, 10, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000, 0x123456789abcdef, 0x7fffffffffffffff, 0x8000000000000000, 0x8000000000000001, ~0ull - 1, ~0ull };
    enum { n = sizeof( v ) / sizeof( v[ 0 ] ) };
    for ( int h = 0; h < n; h++ )
        for ( int l = 0; l < n; l++ )
            for ( int d = 1; d < n; d++ )
            {
                uint64_t q, r;
                if ( v[ h ] < v[ d ] ) /* otherwise the quotient doesn't fit */
                {
                    __asm__ volatile( "divq %4" : "=a"( q ), "=d"( r ) : "0"( v[ l ] ), "1"( v[ h ] ), "r"( v[ d ] ) : "cc" );
                    check( r < v[ d ] && (u128) q * v[ d ] + r == ( ( (u128) v[ h ] << 64 ) | v[ l ] ), "div" );
                }

                s128 dividend = (s128) ( ( (u128) v[ h ] << 64 ) | v[ l ] );
                int64_t divisor = (int64_t) v[ d ];
                u128 a = ( dividend < 0 ) ? -(u128) dividend : (u128) dividend;
                uint64_t b = ( divisor < 0 ) ? -(uint64_t) divisor : (uint64_t) divisor;
                int negative = ( dividend < 0 ) != ( divisor < 0 );
                if ( (uint64_t) ( a >> 64 ) >= b )
                    continue;
                uint64_t magnitude;
                __asm__ volatile( "divq %4" : "=a"( magnitude ), "=d"( r ) : "0"( (uint64_t) a ), "1"( (uint64_t) ( a >> 64 ) ), "r"( b ) : "cc" );
                if ( magnitude > 0x7fffffffffffffffull + negative )
                    continue;
                int64_t sq, sr;
                __asm__ volatile( "idivq %4" : "=a"( sq ), "=d"( sr ) : "0"( v[ l ] ), "1"( v[ h ] ), "r"( divisor ) : "cc" );
                check( (uint64_t) sq == ( negative ? -magnitude : magnitude ), "idiv quotient" );
                check( (uint64_t) sr == ( ( dividend < 0 ) ? -r : r ), "idiv remainder" );
            }
}
#endif

int main( int argc, char ** argv )
{
    (void) argc; (void) argv;
    PREFIX( "0x26" )
    PREFIX( "0x2e" )
    PREFIX( "0x36" )
    PREFIX( "0x3e" )
    stack_flags();
    #ifdef __x86_64__
        /* rex only counts just before the opcode */
        unsigned long r = 0x1111111111111111, s = 0x2222222222222222;
        __asm__ volatile( ".byte 0x48, 0x2e, 0x89, 0xc8" : "+a"( r ) : "c"( s ) );
        if ( 1 == argc ) /* qemu gets this wrong */
            check( 0x22222222 == r, "48 2e mov eax, ecx" );
        divide();
    #endif
    if ( !failures )
        puts( "prefix, flag, and divide tests passed" );
    return ( 0 != failures );
}
'''


class PrefixesAndDivideTests(unittest.TestCase):
    def check(self, bits):
        compiler = x86_toolchain.compiler(bits, 'gcc')
        emulator = Path(os.environ.get('X86_PREFIX_EMULATOR_%d' % bits, str(x86_toolchain.emulator(bits))))
        if not compiler.is_file() or not emulator.is_file():
            self.skipTest('Build the emulators and install the test toolchain')
        with tempfile.TemporaryDirectory(prefix='x64-prefixes-') as temp:
            source, binary = Path(temp) / 'prefixes.c', Path(temp) / 'prefixes.elf'
            source.write_text(PROGRAM.replace('XSP', '"rsp"' if bits == 64 else '"esp"'))
            p = subprocess.run([str(compiler), '-O1', '-static', '-msse2', '-mno-red-zone', str(source), '-o', str(binary)],
                               capture_output=True, text=True, timeout=120)
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            commands = [[str(emulator), str(binary)], [str(emulator), '-t', '-i', str(binary)]]
            qemu = shutil.which('qemu-x86_64' if bits == 64 else 'qemu-i386')
            if qemu:
                commands.append([qemu, str(binary), 'qemu'])
            if platform.system() == 'Linux' and platform.machine() == 'x86_64':
                commands.append([str(binary)]) # a real CPU
            for command in commands:
                p = subprocess.run(command, cwd=temp, capture_output=True, text=True, timeout=120)
                self.assertEqual(p.returncode, 0, command[0] + ': ' + p.stdout[:2000] + p.stderr)
                self.assertIn('prefix, flag, and divide tests passed', p.stdout)

    def test_x64(self):
        self.check(64)

    def test_x32(self):
        self.check(32)


if __name__ == '__main__':
    unittest.main()
