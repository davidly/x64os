"""Check the operand size prefix on instructions that use the stack in 64-bit mode.

Near calls and returns ignore the prefix, and rex.w overrides it for push and pop. Compilers emit "data16 data16 rex.w call"
for calls to __tls_get_addr in shared libraries.
"""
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
static int failures;
static void check( int ok, const char * what ) { if ( !ok ) { failures++; printf( "failed: %s\n", what ); } }
#define BEGIN "lea -256(%%rsp), %%rsp\n mov %%rsp, %%r12\n"
#define END "sub %%rsp, %%r12\n lea 256(%%rsp, %%r12), %%rsp\n mov %%r12, %0"
#define SHIFT( what, code ) { long moved; __asm__ volatile( BEGIN code "\n" END : "=r"( moved ) :: "rax", "rcx", "r12", "memory", "cc" ); check( 0 == moved, what ); }
int main( void )
{
    SHIFT( "data16 rex.w call", ".byte 0x66, 0x66, 0x48, 0xe8, 2, 0, 0, 0\n jmp 2f\n ret\n 2:" );
    SHIFT( "data16 rex.w call through a register", "lea 1f(%%rip), %%rax\n .byte 0x66, 0x48, 0xff, 0xd0\n jmp 2f\n 1: ret\n 2:" );
    long moved;
    uint64_t value = 0x123456789abcdef0ull, result = 0;
    __asm__ volatile( BEGIN "mov %2, %%rax\n .byte 0x66, 0x48, 0x50\n .byte 0x66, 0x48, 0x59\n mov %%rcx, %1\n" END
                      : "=&r"( moved ), "=&r"( result ) : "r"( value ) : "rax", "rcx", "r12", "memory", "cc" );
    check( 0 == moved && value == result, "data16 rex.w push and pop" );
    __asm__ volatile( BEGIN "mov %2, %%rax\n xor %%ecx, %%ecx\n .byte 0x66, 0x50\n sub %%rsp, %%r12\n .byte 0x66, 0x59\n mov %%rcx, %1\n lea 256(%%rsp), %%rsp\n mov %%r12, %0"
                      : "=&r"( moved ), "=&r"( result ) : "r"( value ) : "rax", "rcx", "r12", "memory", "cc" );
    check( 2 == moved && 0xdef0 == result, "16-bit push and pop" );
    if ( !failures )
        puts( "operand prefix stack tests passed" );
    return failures;
}
'''


class OperandPrefixStackTests(unittest.TestCase):
    def test_x64(self):
        compiler = x86_toolchain.compiler(64, 'gcc')
        emulator = Path(os.environ.get('X86_PREFIX_EMULATOR_64', str(x86_toolchain.emulator(64))))
        if not compiler.is_file() or not emulator.is_file():
            self.skipTest('Build x64os and install its test toolchain')
        with tempfile.TemporaryDirectory(prefix='x64-prefix-') as temp:
            source, binary = Path(temp) / 'prefix.c', Path(temp) / 'prefix.elf'
            source.write_text(PROGRAM)
            p = subprocess.run([str(compiler), '-O1', '-static', '-mno-red-zone', str(source), '-o', str(binary)], capture_output=True, text=True, timeout=120)
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
            programs = [str(emulator)]
            if shutil.which('qemu-x86_64'):
                programs.append('qemu-x86_64')
            for program in programs:
                p = subprocess.run([program, str(binary)], cwd=temp, capture_output=True, text=True, timeout=60)
                self.assertEqual(p.returncode, 0, program + ': ' + p.stdout + p.stderr)
                self.assertIn('operand prefix stack tests passed', p.stdout)


if __name__ == '__main__':
    unittest.main()
