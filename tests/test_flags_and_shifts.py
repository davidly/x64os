"""Check the flags cmpxchg and xadd set, movq between xmm registers, packed shifts by unusual counts, and the width of writes."""
import os
from pathlib import Path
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

/* each instruction must set the same flags as the cmp or add it's defined to be like */
#define FLAGS( T, reg, name ) \
    static void name( T acc, T dst, T src ) \
    { \
        unsigned long f, want, all = 0x8d5; \
        T d = dst, a = acc, s = src; \
        __asm__ volatile( "cmpxchg %4, %1\n pushf\n pop %0" : "=r"( f ), "+m"( d ), "+a"( a ) : "m"( d ), reg( s ) : "cc" ); \
        __asm__ volatile( "cmp %2, %1\n pushf\n pop %0" : "=r"( want ) : reg( acc ), reg( dst ) : "cc" ); \
        check( ( f & all ) == ( want & all ), #name " cmpxchg flags" ); \
        check( ( acc == dst ) ? ( d == src ) : ( d == dst && a == dst ), #name " cmpxchg result" ); \
        d = dst; \
        __asm__ volatile( "xadd %2, %1\n pushf\n pop %0" : "=r"( f ), "+m"( d ), "+" reg( s ) :: "cc" ); \
        T t = dst; \
        __asm__ volatile( "add %2, %1\n pushf\n pop %0" : "=r"( want ), "+m"( t ) : reg( src ) : "cc" ); \
        check( ( f & all ) == ( want & all ), #name " xadd flags" ); \
        check( d == t && s == dst, #name " xadd result" ); \
    }
FLAGS( uint8_t, "q", flags8 )
FLAGS( uint16_t, "r", flags16 )
FLAGS( uint32_t, "r", flags32 )
#ifdef __x86_64__
FLAGS( uint64_t, "r", flags64 )
#endif

typedef struct { unsigned long long q[ 2 ]; } __attribute__( ( aligned( 16 ) ) ) xmm;
#define SHIFT( code, low, high ) \
    { \
        xmm x = { { 0x8123456789abcdefull, 0xfedcba9876543210ull } }; \
        __asm__ volatile( "movdqa %0, %%xmm1\n" code "\n movdqa %%xmm1, %0" : "+m"( x ) :: "xmm1" ); \
        check( ( low ) == x.q[ 0 ] && ( high ) == x.q[ 1 ], code ); \
    }

int main( void )
{
    static const uint64_t v[] = { 0, 1, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0x7fffffff, 0x80000000, 0x7fffffffffffffffull, 0x8000000000000000ull, ~0ull };
    for ( unsigned i = 0; i < 12 * 12 * 12; i++ )
    {
        uint64_t a = v[ i % 12 ], b = v[ i / 12 % 12 ], c = v[ i / 144 ];
        flags8( a, b, c );
        flags16( a, b, c );
        flags32( a, b, c );
        #ifdef __x86_64__
            flags64( a, b, c );
        #endif
    }

    xmm from = { { 0x1122334455667788ull, 0x99aabbccddeeff00ull } }, to = { { 1, 2 } };
    __asm__ volatile( "movdqa %1, %%xmm1\n movdqa %0, %%xmm2\n .byte 0x66, 0x0f, 0xd6, 0xca\n movdqa %%xmm2, %0" : "+m"( to ) : "m"( from ) : "xmm1", "xmm2" );
    check( from.q[ 0 ] == to.q[ 0 ] && 0 == to.q[ 1 ], "movq xmm, xmm" );

    const unsigned long long low = 0x8123456789abcdefull, high = 0xfedcba9876543210ull;
    SHIFT( "pslldq $0, %%xmm1", low, high )
    SHIFT( "psrldq $0, %%xmm1", low, high )
    SHIFT( "pslldq $16, %%xmm1", 0, 0 )
    SHIFT( "psllq $64, %%xmm1", 0, 0 )
    SHIFT( "psrlq $200, %%xmm1", 0, 0 )
    SHIFT( "psrlq $63, %%xmm1", 1, 1 )
    SHIFT( "pslld $32, %%xmm1", 0, 0 )
    SHIFT( "psrld $255, %%xmm1", 0, 0 )
    SHIFT( "psrad $32, %%xmm1", 0xffffffffffffffffull, 0xffffffff00000000ull )
    SHIFT( "psllw $33, %%xmm1", 0, 0 )
    SHIFT( "psrlw $32, %%xmm1", 0, 0 )
    SHIFT( "psraw $32, %%xmm1", 0xffff0000ffffffffull, 0xffffffff00000000ull )

    unsigned long r = ~0ul;
    __asm__ volatile( "leaw 0x1234, %w0" : "+r"( r ) );
    check( ( ( ~0ul << 16 ) | 0x1234 ) == r, "lea of 16 bits leaves the rest of the register alone" );
    uint32_t m = 0xaaaaaaaa, selector;
    __asm__ volatile( "movl %%cs, %0" : "=r"( selector ) );
    __asm__ volatile( ".byte 0x8c, 0x08" :: "a"( &m ) : "memory" );
    check( ( 0xaaaa0000 | ( selector & 0xffff ) ) == m && selector < 0x10000, "store a segment register" );
    if ( !failures )
        puts( "flag and shift tests passed" );
    return ( 0 != failures );
}
'''


class FlagsAndShiftsTests(unittest.TestCase):
    def check(self, bits):
        compiler = x86_toolchain.compiler(bits, 'gcc')
        emulator = Path(os.environ.get('X86_FLAGS_EMULATOR_%d' % bits, str(x86_toolchain.emulator(bits))))
        if not compiler.is_file() or not emulator.is_file():
            self.skipTest('Build the emulators and install the test toolchain')
        with tempfile.TemporaryDirectory(prefix='x64-flags-') as temp:
            source, binary = Path(temp) / 'flags.c', Path(temp) / 'flags.elf'
            source.write_text(PROGRAM)
            p = subprocess.run([str(compiler), '-O1', '-static', '-msse2', str(source), '-o', str(binary)], capture_output=True, text=True, timeout=120)
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            programs = [str(emulator)]
            qemu = shutil.which('qemu-x86_64' if bits == 64 else 'qemu-i386')
            if qemu:
                programs.append(qemu)
            for program in programs:
                p = subprocess.run([program, str(binary)], cwd=temp, capture_output=True, text=True, timeout=60)
                self.assertEqual(p.returncode, 0, program + ': ' + p.stdout[:2000] + p.stderr)
                self.assertIn('flag and shift tests passed', p.stdout)

    def test_x64(self):
        self.check(64)

    def test_x32(self):
        self.check(32)


if __name__ == '__main__':
    unittest.main()
