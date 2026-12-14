"""Check the software F2XM1 and FYL2XP1 series against Python Decimal."""
from decimal import Decimal, localcontext
import os
from pathlib import Path
import random
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
ONE = 1 << 63
BIAS = 16383

PROBE = r"""
#define _CRT_SECURE_NO_WARNINGS
#include <cstdio>
#include "x87.hxx"
using x87::ext80;
int main() {
    ext80::set_control_word(0x037f);
    unsigned xe, ye;
    unsigned long long xs, ys;
    while (std::scanf("%x %llx %x %llx", &xe, &xs, &ye, &ys) == 4) {
        ext80 x, y;
        x.sign = xe >> 15; x.exp = xe & 0x7fff; x.sig = xs;
        y.sign = ye >> 15; y.exp = ye & 0x7fff; y.sig = ys;
        ext80 r = ys ? ext80::fyl2xp1_series(x, y) : ext80::f2xm1_series(x);
        std::printf("%04x %016llx\n", unsigned(r.exp | (r.sign << 15)), (unsigned long long)r.sig);
    }
}
"""


def bits(value):
    """Round to nearest even. Zero in the y field selects F2XM1."""
    if not value:
        return '0000 0000000000000000'
    a, b = abs(value).as_integer_ratio()
    e = a.bit_length() - b.bit_length()
    if (a << max(0, -e)) < (b << max(0, e)):
        e -= 1
    sig = round(abs(value) * Decimal(2) ** (63 - e))
    if sig == 2 * ONE:
        sig, e = ONE, e + 1
    return f'{(e + BIAS) | (0x8000 if value < 0 else 0):04x} {sig:016x}'


def vectors():
    rng = random.Random(123)
    two = Decimal(2)
    ln2 = two.ln()
    for log in (False, True):
        for _ in range(2000):
            x = Decimal(rng.randrange(-ONE, ONE)) * two ** (-65 if log else -63)
            y = Decimal(rng.randrange(ONE, 2 * ONE)) * two ** -63 if log else 0
            result = (1 + x).ln() * y / ln2 if log else (x * ln2).exp() - 1
            yield bits(x) + ' ' + bits(y), bits(result)

    # tx87ops allows hardware approximation error. Require exact agreement
    # here using the actual binary operands for the two decimal literals.
    tenth = 0xcccccccccccccccd * two ** -67
    point28 = 0x8f5c28f5c28f5c29 * two ** -65
    edge = 0x95f619980c4336f7 * two ** -65
    for x in (two ** -33, -two ** -60, tenth, Decimal('-.5'), Decimal('.75'),
              Decimal(1), Decimal(-1), 1 - two ** -64, two ** -64 - 1):
        yield bits(x) + ' ' + bits(0), bits((x * ln2).exp() - 1)
    for x, y in ((two ** -50, 1), (-two ** -40, 3), (tenth, 1),
                 (Decimal('-.25'), 1), (point28, -2), (edge, -2), (-edge, -2)):
        yield bits(x) + ' ' + bits(y), bits((1 + x).ln() * y / ln2)

    # The smallest subnormal times 2^16383 is 2^-62. Scaling the log
    # before rounding preserves its significant bits in the normal result.
    yield '0000 0000000000000001 7ffe 8000000000000000', bits(two ** -62 / ln2)
    yield '8000 0000000000000001 0000 0000000000000000', '8000 0000000000000001'
    yield '0000 0000000000000001 8001 8000000000000000', '8000 0000000000000000'


class ExpLogTests(unittest.TestCase):
    def test_series(self):
        compiler = shlex.split(os.environ.get('CXX', '')) or [shutil.which('g++') or shutil.which('clang++')]
        if not compiler[0]:
            self.skipTest('A native GNU-compatible C++ compiler is required')
        with localcontext() as ctx:
            ctx.prec = 110
            inputs, expected = zip(*vectors())
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / 'probe.cxx'
            source.write_text(PROBE)
            binary = Path(tmp) / ('probe.exe' if os.name == 'nt' else 'probe')
            for portable in (False, True):
                with self.subTest(portable=portable):
                    cmd = compiler + ['-std=c++17', '-O2', '-I' + str(ROOT)]
                    if portable:
                        cmd.append('-DX87_FORCE_PORTABLE_U128')
                    subprocess.run(cmd + [str(source), '-o', str(binary)], check=True)
                    output = subprocess.check_output([str(binary)], input='\n'.join(inputs), text=True)
                    results = output.splitlines()
                    self.assertEqual(len(results), len(expected))
                    for operands, want, got in zip(inputs, expected, results):
                        self.assertEqual(want, got, operands)


if __name__ == '__main__':
    unittest.main()
