"""Check i386 syscall result bytes on native and big-endian emulator hosts.

X32_SYSCALL_COMMAND accepts a JSON argv array with absolute paths, e.g.
a SPARC outer followed by bin/x32os. The same i386 fixtures run through it.
"""
import json
import os
from pathlib import Path
import platform
import shutil
import stat
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

STACK_ASM = r'''
.global _start
.text
_start:
    mov $191, %eax
    mov $3, %ebx
    mov $buffer, %ecx
    int $0x80
    test %eax, %eax
    js failure
    mov $4, %eax
    mov $1, %ebx
    mov $buffer, %ecx
    mov $8, %edx
    int $0x80
    cmp $8, %eax
    jne failure
    xor %ebx, %ebx
    jmp exit
failure:
    mov $125, %ebx
exit:
    mov $1, %eax
    int $0x80
.bss
.balign 4
buffer: .space 8
'''


def stat_asm():
    lines = ['.global _start\n.text\n_start:']
    for number, path in [(195, 'file'), (195, 'dir'), (195, 'link'), (196, 'link'), (196, 'file')]:
        lines += [f'mov ${number}, %eax', f'mov ${path}, %ebx', 'call read_stat']
    lines += ['mov $5, %eax', 'mov $file, %ebx', 'xor %ecx, %ecx', 'int $0x80',
              'test %eax, %eax', 'js failure', 'mov %eax, %ebx', 'mov $197, %eax',
              'call read_stat', 'xor %ebx, %ebx', 'jmp exit',
              'read_stat:', 'mov $buffer, %ecx', 'int $0x80', 'test %eax, %eax',
              'js failure', 'mov $4, %eax', 'mov $1, %ebx', 'mov $buffer, %ecx',
              'mov $96, %edx', 'int $0x80', 'cmp $96, %eax', 'jne failure', 'ret',
              'failure:', 'mov $125, %ebx', 'exit:', 'mov $1, %eax', 'int $0x80',
              '.data', 'file: .asciz "file"', 'dir: .asciz "dir"', 'link: .asciz "link"',
              '.bss', '.balign 4', 'buffer: .space 96']
    return '\n'.join(lines) + '\n'


class X32SyscallTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if os.name == 'nt': raise unittest.SkipTest('POSIX fixture permissions and symlinks required')
        target = 'i686-buildroot-linux-gnu'
        folder = 'x86-i686-gcc-14.3.0-macos' if platform.system() == 'Darwin' else target + '-linux'
        prefix = Path(os.environ.get('X32OS_TOOLCHAIN', str(ROOT / 'toolchains' / folder)))
        compiler = prefix / 'bin' / (target + '-gcc')
        cls.command = json.loads(os.environ['X32_SYSCALL_COMMAND']) if 'X32_SYSCALL_COMMAND' in os.environ else [str(ROOT / 'x32os')]
        if not compiler.is_file() or not Path(cls.command[0]).is_file():
            raise unittest.SkipTest('Build x32os and install its i386 cross-compiler')
        cls.temp = tempfile.TemporaryDirectory(prefix='x32 syscall bytes ')
        cls.addClassCleanup(cls.temp.cleanup)
        cls.cwd = Path(cls.temp.name)
        for name, source in [('stack', STACK_ASM), ('stat', stat_asm())]:
            path = cls.cwd / (name + '.s'); path.write_text(source)
            result = subprocess.run([str(compiler), '-static', '-nostdlib', str(path), '-o', str(cls.cwd / name)], capture_output=True, timeout=60)
            if result.returncode: raise AssertionError(result.stderr.decode(errors='replace'))
        with (cls.cwd / 'file').open('wb') as f: f.truncate(0x12345)
        (cls.cwd / 'file').chmod(0o640)
        (cls.cwd / 'dir').mkdir(mode=0o751); (cls.cwd / 'dir').chmod(0o751)
        (cls.cwd / 'link').symlink_to('file')
        os.utime(cls.cwd / 'file', (1700000123, 1700000456))

    def execute(self, command, app):
        result = subprocess.run(command + [str(self.cwd / app)], cwd=self.cwd, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))
        return result.stdout

    def test_ugetrlimit_guest_byte_order(self):
        # A finite, non-palindromic limit exposes swapping errors; infinity does not.
        for kib in [128, 173]:
            with self.subTest(stack_kib=kib):
                raw = self.execute(self.command + ['-s:' + str(kib)], 'stack')
                self.assertEqual(raw, struct.pack('<II', kib * 1024, kib * 1024))

    def check_stat_bytes(self, command):
        raw = self.execute(command, 'stat')
        self.assertEqual(len(raw), 6 * 96)
        paths = [('file', False), ('dir', False), ('link', False), ('link', True), ('file', True), ('file', False)]
        for index, (name, nofollow) in enumerate(paths):
            with self.subTest(call=index, path=name, lstat=nofollow):
                expected = os.lstat(self.cwd / name) if nofollow else os.stat(self.cwd / name)
                buf = raw[index * 96:(index + 1) * 96]
                # Fixed i386 stat64 ABI offsets, independent of the emulator's C++ layout.
                self.assertEqual(struct.unpack_from('<I', buf, 16)[0], expected.st_mode)
                self.assertEqual(struct.unpack_from('<I', buf, 20)[0], expected.st_nlink)
                self.assertEqual(struct.unpack_from('<I', buf, 24)[0], expected.st_uid)
                self.assertEqual(struct.unpack_from('<I', buf, 28)[0], expected.st_gid)
                self.assertEqual(struct.unpack_from('<q', buf, 44)[0], expected.st_size)
                self.assertEqual(struct.unpack_from('<I', buf, 72)[0], int(expected.st_mtime))
        self.assertEqual(struct.unpack_from('<I', raw, 96 + 16)[0] & 0o170000, stat.S_IFDIR)
        self.assertEqual(struct.unpack_from('<I', raw, 3 * 96 + 16)[0] & 0o170000, stat.S_IFLNK)

    def test_stat64_lstat64_fstat64_guest_layout(self):
        self.check_stat_bytes(self.command)

    def test_stat64_qemu_oracle(self):
        qemu = shutil.which('qemu-i386')
        if not qemu: self.skipTest('qemu-i386 is not installed')
        self.check_stat_bytes([qemu])


if __name__ == '__main__': unittest.main()
