"""SSE and x87 math must return quiet NaNs, keeping the operand's sign and payload."""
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
static unsigned checks, failures;
static void check(const char *name, uint64_t a, uint64_t b, uint64_t actual, uint64_t expected) {
    ++checks;
    if (actual == expected) return;
    ++failures;
    fprintf(stderr, "%s %016llx, %016llx: got %016llx expected %016llx\n", name, (unsigned long long)a,
            (unsigned long long)b, (unsigned long long)actual, (unsigned long long)expected);
}
struct Case64 { uint64_t a, b, expected; };
static const Case64 doubles[] = {
    {0x7ff0000042be0000, 0x3ff0000000000000, 0x7ff8000042be0000}, {0x3ff0000000000000, 0x7ff0000042be0000, 0x7ff8000042be0000},
    {0xfff0000000000001, 0x4000000000000000, 0xfff8000000000001}, {0x4000000000000000, 0xfff0000000000001, 0xfff8000000000001},
    {0x7ff0000000000001, 0x7ff0000000000002, 0x7ff8000000000001}, {0x7ff8000000000005, 0x7ff0000000000002, 0x7ff8000000000005},
    {0x7ff0000000000001, 0x7ff8000000000005, 0x7ff8000000000001}, {0x7ff0000000000001, 0x7ff0000000000000, 0x7ff8000000000001},
    {0x7ff8000000000005, 0x3ff0000000000000, 0x7ff8000000000005},
    {0xfff0000000000001, 0xfff8000000000005, 0xfff8000000000001}, {0xfff8000000000005, 0xfff8000000000002, 0xfff8000000000005},
};
struct Case32 { uint32_t a, b, expected; };
static const Case32 floats[] = {
    {0x7f8bc868, 0x3f800000, 0x7fcbc868}, {0x3f800000, 0x7f8bc868, 0x7fcbc868},
    {0xff800001, 0x40000000, 0xffc00001}, {0x7f800001, 0x7f800002, 0x7fc00001},
    {0x7fc00005, 0x7f800002, 0x7fc00005}, {0x7f800001, 0x7f800000, 0x7fc00001},
    {0xffc00005, 0xff800002, 0xffc00005},
};
// the memory operands stay integers so that the compiler never loads them with x87 instructions, which would quiet them
#define SSE(op, load, type, c) { type r; \
    asm volatile(load " %1, %%xmm0; " load " %2, %%xmm1; " op " %%xmm1, %%xmm0; " load " %%xmm0, %0" \
                 : "=m"(r) : "m"(c.a), "m"(c.b) : "xmm0", "xmm1"); check(op, c.a, c.b, r, c.expected); }
#define X87(op) { unsigned char r[10]; uint64_t m; \
    asm volatile("fldt %1; fld1; " op "; fstpt %0" : "=m"(r) : "m"(snan) : "st", "st(1)"); \
    memcpy(&m, r, 8); check(op, 0x8000000000000123, 1, m, 0xc000000000000123); }
int main(int argc, char **) {
    // With two NaNs, SSE returns the first (Intel SDM volume 1, table 4-7). QEMU 10.2 wrongly applies the x87 rule, which
    // is to return the one with the larger significand, so an argument skips those cases.
    bool one_nan = argc > 1;
    for (const Case64 &c : doubles) {
        if (one_nan && c.a << 1 > 0xffe0000000000000 && c.b << 1 > 0xffe0000000000000) continue;
        SSE("addsd", "movsd", uint64_t, c) SSE("subsd", "movsd", uint64_t, c)
        SSE("mulsd", "movsd", uint64_t, c) SSE("divsd", "movsd", uint64_t, c)
        SSE("addpd", "movsd", uint64_t, c) SSE("mulpd", "movsd", uint64_t, c)
    }
    for (const Case32 &c : floats) {
        if (one_nan && c.a << 1 > 0xff000000 && c.b << 1 > 0xff000000) continue;
        SSE("addss", "movss", uint32_t, c) SSE("subss", "movss", uint32_t, c)
        SSE("mulss", "movss", uint32_t, c) SSE("divss", "movss", uint32_t, c)
        SSE("addps", "movss", uint32_t, c) SSE("mulps", "movss", uint32_t, c)
    }
    static const unsigned char snan[10] = {0x23, 1, 0, 0, 0, 0, 0, 0x80, 0xff, 0x7f};
    X87("faddp") X87("fsubp") X87("fmulp") X87("fdivp")
    if (failures) return 1;
    printf("x86 NaN: %u checks passed\n", checks);
}
'''


class NanTests(unittest.TestCase):
    def check_mode(self, mode):
        name = 'x32os' if mode == 32 else 'x64os'
        target = ('i686' if mode == 32 else 'x86_64') + '-buildroot-linux-gnu'
        folder = (('x86-i686' if mode == 32 else 'x86-64') + '-gcc-14.3.0-macos'
                  if platform.system() == 'Darwin' else target + '-linux')
        prefix = Path(os.environ.get(name.upper() + '_TOOLCHAIN', str(ROOT/'toolchains'/folder)))
        compiler = prefix/'bin'/(target + '-g++')
        command = json.loads(os.environ.get('X86_NAN_COMMAND_' + str(mode), json.dumps([str(ROOT/name)])))
        if not compiler.is_file(): self.skipTest('Install the ' + name + ' test toolchain')
        with tempfile.TemporaryDirectory(prefix='x86-nan-') as temp:
            source = Path(temp)/'nan.cxx'; binary = Path(temp)/'nan.elf'
            source.write_text(SOURCE)
            p = subprocess.run([str(compiler), '-O1', '-msse2', '-static', str(source), '-o', str(binary)],
                               capture_output=True, text=True, timeout=120)
            self.assertEqual(p.returncode, 0, p.stdout+p.stderr)
            programs = [(command, [], 112)]
            qemu = shutil.which('qemu-i386' if mode == 32 else 'qemu-x86_64')
            if qemu: programs.insert(0, ([qemu], ['one-nan'], 64))
            for executable, arguments, count in programs:
                p = subprocess.run(executable+[str(binary)]+arguments, capture_output=True, text=True, timeout=120)
                self.assertEqual(p.returncode, 0, str(executable)+': '+p.stdout+p.stderr)
                self.assertIn('x86 NaN: %d checks passed' % count, p.stdout)

    def test_x32_nans(self): self.check_mode(32)
    def test_x64_nans(self): self.check_mode(64)


if __name__ == '__main__': unittest.main()
