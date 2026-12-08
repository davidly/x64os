"""Check x87 and SSE integer rounding against fixed vectors and QEMU."""
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
struct Case { double input; int expected[4]; };
static const Case cases[] = {
    {0.0, {0,0,0,0}}, {-0.0, {0,0,0,0}},
    {0.25, {0,0,1,0}}, {-0.25, {0,-1,0,0}},
    {0.5, {0,0,1,0}}, {-0.5, {0,-1,0,0}},
    {1.5, {2,1,2,1}}, {-1.5, {-2,-2,-1,-1}},
    {2.5, {2,2,3,2}}, {-2.5, {-2,-3,-2,-2}},
    {3.5, {4,3,4,3}}, {-3.5, {-4,-4,-3,-3}},
    {2.25, {2,2,3,2}}, {-2.25, {-2,-3,-2,-2}},
    {2.75, {3,2,3,2}}, {-2.75, {-3,-3,-2,-2}},
    {8388609.0, {8388609,8388609,8388609,8388609}},
};
int main() {
    unsigned short original_cw;
    unsigned original_mxcsr;
    asm volatile("fnstcw %0; stmxcsr %1" : "=m"(original_cw), "=m"(original_mxcsr));
    unsigned checks = 0;
    // Vary the other unit's rounding mode too: SSE uses MXCSR, x87 uses CW.
    for (unsigned other=0; other<4; ++other)
    for (unsigned mode=0; mode<4; ++mode)
    for (const Case &c : cases) {
        unsigned short cw = (original_cw & ~0xc00) | (mode << 10);
        unsigned mxcsr = (original_mxcsr & ~0x6000) | (other << 13);
        double actual;
        asm volatile("fldcw %1; ldmxcsr %2; fldl %3; frndint; fstpl %0"
                     : "=m"(actual) : "m"(cw), "m"(mxcsr), "m"(c.input) : "st", "memory");
        double expected = c.expected[mode];
        uint64_t expected_bits, actual_bits, input_bits;
        memcpy(&expected_bits, &expected, 8);
        memcpy(&actual_bits, &actual, 8);
        memcpy(&input_bits, &c.input, 8);
        if (!c.expected[mode]) expected_bits = input_bits & (UINT64_C(1)<<63);
        if (actual_bits != expected_bits) {
            fprintf(stderr, "FRNDINT mode %u input %.2f: got %016llx expected %016llx\n",
                    mode, c.input, (unsigned long long)actual_bits, (unsigned long long)expected_bits);
            return 1;
        }
        ++checks;
        cw = (original_cw & ~0xc00) | (other << 10);
        mxcsr = (original_mxcsr & ~0x6000) | (mode << 13);
        int from_double, from_float;
        float f = c.input;
        asm volatile("fldcw %2; ldmxcsr %3; cvtsd2si %4, %0; cvtss2si %5, %1"
                     : "=r"(from_double), "=r"(from_float)
                     : "m"(cw), "m"(mxcsr), "m"(c.input), "m"(f) : "memory");
        if (from_double != c.expected[mode] || from_float != c.expected[mode]) {
            fprintf(stderr, "CVT mode %u input %.2f: double %d float %d expected %d\n",
                    mode, c.input, from_double, from_float, c.expected[mode]);
            return 1;
        }
        checks += 2;
    }
    struct ExtendedCase { long double input, expected[4]; };
    const ExtendedCase extended[] = {
        {9007199254740992.5L, {9007199254740992.L,9007199254740992.L,9007199254740993.L,9007199254740992.L}},
        {-9007199254740992.5L, {-9007199254740992.L,-9007199254740993.L,-9007199254740992.L,-9007199254740992.L}},
        {9007199254740993.5L, {9007199254740994.L,9007199254740993.L,9007199254740994.L,9007199254740993.L}},
        {-9007199254740993.5L, {-9007199254740994.L,-9007199254740994.L,-9007199254740993.L,-9007199254740993.L}},
        {0x1p-16445L, {0.L,0.L,1.L,0.L}},
        {-0x1p-16445L, {-0.L,-1.L,-0.L,-0.L}},
        {__builtin_infl(), {__builtin_infl(),__builtin_infl(),__builtin_infl(),__builtin_infl()}},
        {-__builtin_infl(), {-__builtin_infl(),-__builtin_infl(),-__builtin_infl(),-__builtin_infl()}},
    };
    for (unsigned mode=0; mode<4; ++mode)
    for (const ExtendedCase &c : extended) {
        unsigned short cw = (original_cw & ~0xc00) | (mode << 10);
        long double actual;
        asm volatile("fldcw %1; fldt %2; frndint; fstpt %0"
                     : "=m"(actual) : "m"(cw), "m"(c.input) : "st", "memory");
        if (memcmp(&actual, &c.expected[mode], 10)) {
            fprintf(stderr, "extended FRNDINT mode %u failed\n", mode);
            return 1;
        }
        ++checks;
    }
    asm volatile("fldcw %0; ldmxcsr %1" : : "m"(original_cw), "m"(original_mxcsr));
    printf("x86 rounding: %u checks passed\n", checks);
}
'''


class RoundingTests(unittest.TestCase):
    def check_mode(self, mode):
        name = 'x32os' if mode == 32 else 'x64os'
        target = ('i686' if mode == 32 else 'x86_64') + '-buildroot-linux-gnu'
        folder = (('x86-i686' if mode == 32 else 'x86-64') + '-gcc-14.3.0-macos'
                  if platform.system() == 'Darwin' else target + '-linux')
        prefix = Path(os.environ.get(name.upper() + '_TOOLCHAIN', str(ROOT/'toolchains'/folder)))
        compiler = prefix/'bin'/(target + '-g++')
        command = json.loads(os.environ.get('X86_ROUND_COMMAND_' + str(mode), json.dumps([str(ROOT/name)])))
        if not compiler.is_file(): self.skipTest('Install the ' + name + ' test toolchain')
        with tempfile.TemporaryDirectory(prefix='x86-rounding-') as temp:
            source = Path(temp)/'round.cxx'; binary = Path(temp)/'round.elf'
            source.write_text(SOURCE)
            p = subprocess.run([str(compiler), '-O1', '-msse2', '-static', str(source), '-o', str(binary)],
                               capture_output=True, text=True, timeout=120)
            self.assertEqual(p.returncode, 0, p.stdout+p.stderr)
            programs = [command]
            qemu = shutil.which('qemu-i386' if mode == 32 else 'qemu-x86_64')
            if qemu: programs.insert(0, [qemu])
            for executable in programs:
                p = subprocess.run(executable+[str(binary)], capture_output=True, text=True, timeout=120)
                self.assertEqual(p.returncode, 0, str(executable)+': '+p.stdout+p.stderr)
                self.assertIn('x86 rounding: 848 checks passed', p.stdout)

    def test_x32_rounding_modes(self): self.check_mode(32)
    def test_x64_rounding_modes(self): self.check_mode(64)


if __name__ == '__main__': unittest.main()
