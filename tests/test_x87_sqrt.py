"""x87 sqrt vectors and an independent MPFR oracle for both u128 backends."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class SqrtTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.compiler = shlex.split(os.environ.get('CXX', '')) or [shutil.which('clang++') or shutil.which('g++') or '']
        if not cls.compiler[0]:
            raise unittest.SkipTest('A native GNU-compatible C++ compiler is required')
        cls.temp = tempfile.TemporaryDirectory(prefix='x87-sqrt-')
        cls.addClassCleanup(cls.temp.cleanup)
        cls.mpfr_flags = None
        if shutil.which('pkg-config'):
            p = subprocess.run(['pkg-config', '--cflags', '--libs', 'mpfr', 'gmp'], capture_output=True, text=True)
            if p.returncode == 0:
                flags = shlex.split(p.stdout)
                # pkg-config may describe a different toolchain than CXX, such as MSYS2's MPFR with an
                # MSVC-targeting clang++, whose headers and libraries can't be mixed. Use it only if it links.
                probe = Path(cls.temp.name) / 'mpfr_probe.cxx'
                probe.write_text('#include <mpfr.h>\nint main() { mpfr_t x; mpfr_init2(x, 64); mpfr_clear(x); return 0; }\n')
                p = subprocess.run(cls.compiler + [str(probe), '-o', str(probe.with_suffix('.exe'))] + flags,
                                   capture_output=True, text=True, timeout=120)
                if p.returncode == 0:
                    cls.mpfr_flags = flags

    def check_backend(self, portable, oracle=False):
        if oracle and self.mpfr_flags is None:
            self.skipTest('MPFR development headers/pkg-config usable by this compiler are required for the independent oracle')
        binary = Path(self.temp.name) / ('sqrt-' + str(portable) + '-' + str(oracle))
        command = self.compiler + ['-std=c++17', '-O2', '-I' + str(ROOT)]
        if portable:
            command += ['-DX87_FORCE_PORTABLE_U128']
        if oracle:
            command += ['-DX87_SQRT_MPFR']
        command += [str(ROOT / 'tests/x87_sqrt_tests.cxx'), '-o', str(binary)]
        if oracle:
            command += self.mpfr_flags
        p = subprocess.run(command, capture_output=True, text=True, timeout=120)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        p = subprocess.run([str(binary)], capture_output=True, text=True, timeout=120)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertIn('checks passed', p.stdout)
        if oracle:
            self.assertIn('8144 inputs, 3 precisions, 4 rounding modes', p.stdout)

    def test_native_vectors(self):
        self.check_backend(False)

    def test_portable_vectors(self):
        self.check_backend(True)

    def test_native_mpfr(self):
        self.check_backend(False, True)

    def test_portable_mpfr(self):
        self.check_backend(True, True)


if __name__ == '__main__':
    unittest.main()
