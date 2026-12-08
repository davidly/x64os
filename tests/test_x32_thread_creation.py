"""i686 guests can handle unsupported thread creation without panicking."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TARGET = 'i686-buildroot-linux-gnu'


class X32ThreadCreationTests(unittest.TestCase):
    def test_pthread_create_reports_permission_denied(self):
        prefix = Path(os.environ.get('X32OS_TOOLCHAIN', ROOT / 'toolchains' / (TARGET + '-linux')))
        compiler = prefix / 'bin' / (TARGET + '-gcc')
        emulator = Path(os.environ.get('X32OS_EMULATOR', ROOT / 'x32os'))
        if not compiler.is_file() or not emulator.is_file():
            self.skipTest('The x32os emulator and Linux i686 cross-compiler are required')

        with tempfile.TemporaryDirectory(prefix='x32-thread-test-') as directory:
            result = subprocess.run(
                [str(compiler), '-static', '-pthread', '-x', 'c', '-', '-o', 'probe'],
                input=r'''
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static void *worker(void *data) {
    (void)data;
    _exit(5);
}

int main(void) {
    void *page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED || mprotect(page, 4096, PROT_READ | PROT_WRITE) != 0)
        return 1;

    errno = 0;
    if (syscall(SYS_clone3, NULL, 0) != -1 || errno != ENOSYS)
        return 2;

    pthread_t thread;
    int error = pthread_create(&thread, NULL, worker, NULL);
    if (error != EACCES) {
        fprintf(stderr, "pthread_create returned %d, expected EACCES\n", error);
        return 3;
    }
    puts("thread creation denied");
    return 0;
}
''',
                cwd=directory, text=True, capture_output=True, timeout=60,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run(
                [str(emulator), './probe'], cwd=directory, text=True, capture_output=True, timeout=30,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual(result.stdout, 'thread creation denied\n')
            self.assertEqual(result.stderr, '')
