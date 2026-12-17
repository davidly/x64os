"""Syscalls must accept guest buffers that Linux accepts: at any byte address, with
optional pointers left NULL, and without writing past the guest's structure.
Also checks the ELF information display, with and without a symbol string table.

Run against an ms.sh build as well: UBSan reports host accesses that are misaligned.
X86_GUEST_MEMORY_COMMAND_32 and _64 accept a JSON argv array for another emulator.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

import x86_toolchain

SOURCE = r'''
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define GUARD 0xa5
static unsigned char area[1024] __attribute__((aligned(16)));
static int failures;
static void fail(const char *what, long value) { printf("FAIL %s: %ld errno %d\n", what, value, errno); ++failures; }

/* Returns an odd address with guard bytes on both sides. */
static void *odd(void) { memset(area, GUARD, sizeof area); errno = 0; return area + 17; }
static void guards(const char *what, int length) {
    if (area[16] != GUARD) fail(what, -1000);
    for (unsigned i = 17 + length; i < sizeof area; i++)
        if (area[i] != GUARD) { fail(what, i); return; }
}
#define CHECK(what, length, call) do { void *p = odd(); long r = (call); if (r) fail(what, r); guards(what, length); } while (0)

static void touched(const char *what, int length) {
    for (int i = 0; i < length; i++) if (area[17 + i] != GUARD) return;
    fail(what, -2000);
}

static int child(int code) {
    int pid = syscall(SYS_fork); /* glibc uses clone, which the emulator rejects */
    if (!pid) _exit(code);
    return pid;
}

static int run(char **argv, char **envp) {
    int status = 0, pid = syscall(SYS_fork);
    if (!pid) { syscall(SYS_execve, "/bin/sh", argv, envp); _exit(99); }
    if (syscall(SYS_wait4, pid, &status, 0, NULL) != pid) return -1;
    return status;
}

int main(void) {
    const int word = sizeof(long);
    int fds[2];
    char c = 'x';

    CHECK("pipe", 8, syscall(SYS_pipe, p));
    memcpy(fds, area + 17, sizeof fds);
    if (write(fds[1], &c, 1) != 1 || read(fds[0], &c, 1) != 1) fail("pipe descriptors", fds[0]);
    close(fds[0]); close(fds[1]);

    { void *p = odd(); if (syscall(SYS_times, p) == -1) fail("times", -1); guards("times", 4 * word); touched("times", 4 * word); }
    { void *p = odd(); long t = syscall(SYS_time, p), stored = 0; memcpy(&stored, p, word);
      if (t != stored || t < 1700000000) fail("time", t); guards("time", word); }
    CHECK("getrlimit", 2 * word, syscall(SYS_getrlimit, 7, p));
    touched("getrlimit", 2 * word);

    int file = open("probe", O_RDONLY);
#ifdef __i386__
    CHECK("ugetrlimit", 8, syscall(SYS_ugetrlimit, 3, p));
    CHECK("stat", 64, syscall(SYS_stat, "probe", p));
    CHECK("lstat", 64, syscall(SYS_lstat, "probe", p));
    CHECK("fstat", 64, syscall(SYS_fstat, file, p));
    CHECK("stat64", 96, syscall(SYS_stat64, "probe", p));
    CHECK("lstat64", 96, syscall(SYS_lstat64, "probe", p));
    CHECK("fstat64", 96, syscall(SYS_fstat64, file, p));
    touched("fstat64", 96);
    { int *p = odd(); int in[4] = { 1, 0, 0xfffff, 0x51 }; memcpy(p, in, 16);
      if (syscall(SYS_get_thread_area, p)) fail("get_thread_area", -1); guards("get_thread_area", 16); }
    { int *p = odd(); unsigned in[6] = { 0, 8192, 3, 0x22, -1u, 0 }; memcpy(p, in, 24);
      unsigned r = syscall(SYS_mmap, p);
      if (r > 0xfffff000u) fail("old_mmap", r); else { memset((void *) r, 1, 8192); if (syscall(SYS_munmap, r, 8192)) fail("munmap", -1); }
      if (memcmp(p, in, 24)) fail("old_mmap changed its arguments", 0); guards("old_mmap", 24); }
#else
    CHECK("stat", 144, syscall(SYS_stat, "probe", p));
    CHECK("lstat", 144, syscall(SYS_lstat, "probe", p));
    CHECK("fstat", 144, syscall(SYS_fstat, file, p));
    CHECK("newfstatat", 144, syscall(SYS_newfstatat, AT_FDCWD, "probe", p, 0));
    { long *p = odd(), base; if (syscall(SYS_arch_prctl, 0x1003, p)) fail("arch_prctl", -1);
      memcpy(&base, p, 8); if (base != (long) __builtin_thread_pointer()) fail("arch_prctl base", base); guards("arch_prctl", 8); }
    { unsigned char *p = odd(); uint64_t flags = 0x10000; memset(p, 0, 88); memcpy(p, &flags, 8);
      if (syscall(SYS_clone3, p, 88) != -1 || errno != ENOSYS) fail("clone3", errno); }
#endif
    close(file);

    /* Every byte of an odd-sized request is filled, and no others. */
    { int changed = 0;
      for (int i = 0; i < 16; i++) { void *p = odd(); if (syscall(SYS_getrandom, p, 7, 0) != 7) fail("getrandom", -1);
                                     guards("getrandom", 7); changed |= area[17 + 6] != GUARD; }
      if (!changed) fail("getrandom last byte", 0); }
    { int *p = odd(), value = 5; memcpy(p, &value, 4); syscall(SYS_futex, p, 1, 1, NULL, NULL, 0); }

    { int fd = open("probe", O_RDONLY); if (syscall(SYS_ioctl, fd, 0x540b, 0) != -1) fail("ioctl TCFLSH on a file", 0); close(fd); }

    /* wait4's status and rusage are optional. rusage has the guest's layout, not the host's. */
    const int rusage = 2 * 2 * word + 14 * word;
    { int pid = child(3); long r = syscall(SYS_wait4, pid, NULL, 0, NULL); if (r != pid) fail("wait4 NULL", r); }
    { int pid = child(7), status; void *p = odd(); long r = syscall(SYS_wait4, pid, p, 0, NULL); memcpy(&status, p, 4);
      if (r != pid || status != 7 << 8) fail("wait4 status", status); guards("wait4 status", 4); }
    { int pid = child(8), status = 0; void *p = odd(); long r = syscall(SYS_wait4, pid, &status, 0, p), tv[2]; memcpy(tv, p, sizeof tv);
      if (r != pid || status != 8 << 8) fail("wait4 rusage", r);
      if (tv[0] < 0 || tv[0] > 60 || tv[1] < 0 || tv[1] > 999999) fail("wait4 ru_utime", tv[1]);
      guards("wait4 rusage", rusage); touched("wait4 rusage", rusage); }
    { void *p = odd(); if (syscall(SYS_wait4, -1, p, 0, NULL) != -1 || errno != ECHILD) fail("wait4 ECHILD", errno); guards("wait4 ECHILD", 0); }
#ifdef __i386__
    { int pid = child(3); long r = syscall(SYS_waitpid, pid, NULL, 0); if (r != pid) fail("waitpid NULL", r); }
    { int pid = child(9), status; void *p = odd(); long r = syscall(SYS_waitpid, pid, p, 0); memcpy(&status, p, 4);
      if (r != pid || status != 9 << 8) fail("waitpid status", status); guards("waitpid", 4); }
#endif

    /* execve: odd argument vectors, more than 100 entries, and a NULL environment */
    static char *vector[160], *environment[160];
    static unsigned char misaligned[2][sizeof vector + 1] __attribute__((aligned(16)));
    static char names[150][16];
    vector[0] = "sh"; vector[1] = "-c"; vector[2] = "exit $(($# + ${V149:-0}))"; vector[3] = "name";
    for (int i = 4; i < 154; i++) vector[i] = "a";
    for (int i = 0; i < 150; i++) { sprintf(names[i], "V%d=%d", i, i == 149 ? 20 : 1); environment[i] = names[i]; }
    memcpy(misaligned[0] + 1, vector, sizeof vector);
    memcpy(misaligned[1] + 1, environment, sizeof environment);
    { int r = run((char **) (misaligned[0] + 1), (char **) (misaligned[1] + 1)); if (r != 170 << 8) fail("execve", r); }
    { int r = run(vector, NULL); if (r != 150 << 8) fail("execve NULL environment", r); }

    puts(failures ? "guest memory: failed" : "guest memory: passed");
    return failures != 0;
}
'''


class GuestMemoryTests(unittest.TestCase):
    def check_mode(self, mode):
        compiler = x86_toolchain.compiler(mode, 'gcc')
        emulator = x86_toolchain.emulator(mode)
        command = json.loads(os.environ.get('X86_GUEST_MEMORY_COMMAND_' + str(mode), json.dumps([str(emulator)])))
        if os.name == 'nt':
            self.skipTest('fork and execve need a POSIX host')
        if not compiler.is_file() or not Path(command[0]).is_file():
            self.skipTest('Build ' + x86_toolchain.emulator_name(mode) + ' and install its test toolchain')
        with tempfile.TemporaryDirectory(prefix='x86-guest-memory-') as directory:
            built = subprocess.run([str(compiler), '-static', '-O1', '-x', 'c', '-', '-o', 'probe'], input=SOURCE,
                                   cwd=directory, capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stderr)
            result = subprocess.run(command + ['probe'], cwd=directory, capture_output=True, text=True,
                                    stdin=subprocess.DEVNULL, timeout=120)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('guest memory: passed', result.stdout)
            self.assertNotIn('runtime error', result.stderr)

            # A stripped image has only the section name table.
            strip = x86_toolchain.compiler(mode, 'strip')
            subprocess.run([str(strip), '-o', 'stripped', 'probe'], cwd=directory, check=True, timeout=120)
            for image in ('probe', 'stripped'):
                info = subprocess.run(command + ['-n', '-v', image], cwd=directory, capture_output=True, text=True,
                                      errors='replace', timeout=120)
                self.assertEqual(info.returncode, 0, info.stderr)
                self.assertRegex(info.stdout, r'\.text +program data')
                self.assertNotIn('runtime error', info.stderr)

    def test_x32_buffers(self):
        self.check_mode(32)

    def test_x64_buffers(self):
        self.check_mode(64)


if __name__ == '__main__':
    unittest.main()
